// Studio E2E: regression tests for defects the owner found by hand (ADR-2694). Each one is the interaction as the owner
// did it, through the pointer and keyboard, checked against what should have happened. A test marked knownDefect fails
// until the branch named merges; once it passes the run says UNEXPECTED PASS, and the mark comes off.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "app/offline_worker.hpp"
#include "assets/image.hpp"
#include "assets/video_writer.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/shell/shell.hpp"
#include "ui/kit/icons.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include "core/log.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include <filesystem>
#include <map>
#include <memory>

namespace avgen::app::e2e {

namespace {
constexpr const char* kThreadWindow = "###create.thread"; // Create's conversation, and the composer under it

// A one-triangle GLB, generated: the smallest model asset.import will load.
std::string tinyGlb() {
    std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
        R"("meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],)"
        R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],)"
        R"("bufferViews":[{"buffer":0,"byteLength":36}],"buffers":[{"byteLength":36}]})";
    while (json.size() % 4 != 0) {
        json += ' ';
    }
    const float tri[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    const auto u32 = [](std::uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); };
    std::string out = "glTF" + u32(2) + u32(static_cast<std::uint32_t>(12 + 8 + json.size() + 8 + sizeof tri));
    out += u32(static_cast<std::uint32_t>(json.size())) + "JSON" + json;
    out += u32(sizeof tri) + std::string("BIN\0", 4) + std::string(reinterpret_cast<const char*>(tri), sizeof tri);
    return out;
}

void writeFile(const std::filesystem::path& file, const std::string& bytes) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

// Settings' combos carry no label of their own: the Model column's are the unlabelled controls under the "Model" header,
// top to bottom (Orchestrator, Engine agent, Art agent).
std::pair<float, float> modelComboAt(Driver& d, int row, const char* column = "Model") {
    float headerX = 0.0f;
    float headerY = 0.0f;
    for (const Item& it : d.items().items()) {
        if (it.window.find("settings-content") != std::string::npos && it.shown() == column) {
            headerX = it.rect.x0;
            headerY = it.rect.y1;
        }
    }
    std::vector<const Item*> found;
    for (const Item& it : d.items().items()) {
        if (it.window.find("settings-content") != std::string::npos && !it.labelled && it.reachable() &&
            std::abs(it.rect.x0 - headerX) < 6.0f && it.rect.y0 > headerY) {
            found.push_back(&it);
        }
    }
    std::sort(found.begin(), found.end(), [](const Item* a, const Item* b) { return a->rect.y0 < b->rect.y0; });
    if (headerX == 0.0f || static_cast<int>(found.size()) <= row) {
        return {-1.0f, -1.0f};
    }
    return {found[static_cast<std::size_t>(row)]->centre().x, found[static_cast<std::size_t>(row)]->centre().y};
}

// Wheels Settings > Claude down, one notch at a time, until the Agents table's header and its rows 0..`lastRow` are in view:
// how far that is depends on what the page shows above the table.
StepResult scrollToAgents(Driver& d, int lastRow) {
    const ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
    if (w == nullptr) {
        return StepResult::fail("Settings has no window");
    }
    if (d.phase() == 0) {
        if (modelComboAt(d, lastRow).first >= 0.0f) {
            d.setNum("_notches", 0.0);
            return StepResult::done();
        }
        d.setNum("_notches", d.num("_notches") + 1.0);
        if (d.num("_notches") > 40.0) {
            return StepResult::fail("the Agents table did not come into view");
        }
    }
    const StepResult r = d.scroll(w->Pos.x + w->Size.x * 0.7f, w->Pos.y + w->Size.y * 0.6f, -1.0f, 1);
    if (r.state != StepState::Done) {
        return r;
    }
    d.setPhase(0);
    return StepResult::running("scrolling to the Agents table");
}

std::string fakeClaudeLog(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
} // namespace

namespace {

// A GLB with one quad and three 2048 px embedded textures (a stand-in for a big model: a few seconds to decode and
// upload), generated here so no asset is needed. Returns an error text, empty when written.
std::string writeTexturedGlb(const std::filesystem::path& path) {
    std::vector<std::uint8_t> bin;
    const auto append = [&](const void* data, std::size_t bytes) {
        const std::size_t at = bin.size();
        const auto* p = static_cast<const std::uint8_t*>(data);
        bin.insert(bin.end(), p, p + bytes);
        while (bin.size() % 4 != 0) {
            bin.push_back(0);
        }
        return at;
    };
    const std::vector<float> positions = {-1, 0, 0, 1, 0, 0, 1, 2, 0, -1, 2, 0};
    const std::vector<float> normals = {0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1};
    const std::vector<float> uvs = {0, 1, 1, 1, 1, 0, 0, 0};
    const std::vector<std::uint16_t> indices = {0, 1, 2, 0, 2, 3};
    const std::size_t posAt = append(positions.data(), positions.size() * 4);
    const std::size_t nrmAt = append(normals.data(), normals.size() * 4);
    const std::size_t uvAt = append(uvs.data(), uvs.size() * 4);
    const std::size_t idxAt = append(indices.data(), indices.size() * 2);
    nlohmann::json images = nlohmann::json::array();
    nlohmann::json views = {{{"buffer", 0}, {"byteOffset", posAt}, {"byteLength", 48}},
                            {{"buffer", 0}, {"byteOffset", nrmAt}, {"byteLength", 48}},
                            {{"buffer", 0}, {"byteOffset", uvAt}, {"byteLength", 32}},
                            {{"buffer", 0}, {"byteOffset", idxAt}, {"byteLength", 12}}};
    for (int t = 0; t < 3; ++t) {
        const std::uint32_t size = 2048;
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(size) * size * 4);
        std::uint32_t h = 2166136261u + static_cast<std::uint32_t>(t);
        for (std::size_t i = 0; i < rgba.size(); i += 4) {
            h = h * 1664525u + 1013904223u;
            const std::uint32_t x = static_cast<std::uint32_t>(i / 4) % size;
            const std::uint32_t y = static_cast<std::uint32_t>(i / 4) / size;
            rgba[i] = static_cast<std::uint8_t>(x / 8 + ((h >> 24) & 15));
            rgba[i + 1] = static_cast<std::uint8_t>(y / 8 + ((h >> 20) & 15));
            rgba[i + 2] = static_cast<std::uint8_t>(96 + t * 40 + ((h >> 16) & 15));
            rgba[i + 3] = 255;
        }
        const auto png = assets::encodePng(size, size, rgba);
        if (!png) {
            return "encodePng: " + png.error().message;
        }
        const std::size_t at = append(png->data(), png->size());
        views.push_back({{"buffer", 0}, {"byteOffset", at}, {"byteLength", png->size()}});
        images.push_back({{"bufferView", 4 + t}, {"mimeType", "image/png"}});
    }
    nlohmann::json doc = {
        {"asset", {{"version", "2.0"}}},
        {"scene", 0},
        {"scenes", {{{"nodes", {0}}}}},
        {"nodes", {{{"mesh", 0}, {"name", "quad"}}}},
        {"meshes", {{{"primitives", {{{"attributes", {{"POSITION", 0}, {"NORMAL", 1}, {"TEXCOORD_0", 2}}}, {"indices", 3}, {"material", 0}}}}}}},
        {"materials", {{{"pbrMetallicRoughness", {{"baseColorTexture", {{"index", 0}}}, {"metallicRoughnessTexture", {{"index", 1}}}}},
                        {"normalTexture", {{"index", 2}}}}}},
        {"textures", {{{"source", 0}}, {{"source", 1}}, {{"source", 2}}}},
        {"images", images},
        {"samplers", nlohmann::json::array()},
        {"buffers", {{{"byteLength", bin.size()}}}},
        {"bufferViews", views},
        {"accessors", {{{"bufferView", 0}, {"componentType", 5126}, {"count", 4}, {"type", "VEC3"}, {"min", {-1, 0, 0}}, {"max", {1, 2, 0}}},
                       {{"bufferView", 1}, {"componentType", 5126}, {"count", 4}, {"type", "VEC3"}},
                       {{"bufferView", 2}, {"componentType", 5126}, {"count", 4}, {"type", "VEC2"}},
                       {{"bufferView", 3}, {"componentType", 5123}, {"count", 6}, {"type", "SCALAR"}}}}};
    std::string json = doc.dump();
    while (json.size() % 4 != 0) {
        json.push_back(' ');
    }
    std::vector<std::uint8_t> glb;
    const auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            glb.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
        }
    };
    u32(0x46546C67u);
    u32(2);
    u32(static_cast<std::uint32_t>(12 + 8 + json.size() + 8 + bin.size()));
    u32(static_cast<std::uint32_t>(json.size()));
    u32(0x4E4F534Au);
    glb.insert(glb.end(), json.begin(), json.end());
    u32(static_cast<std::uint32_t>(bin.size()));
    u32(0x004E4942u);
    glb.insert(glb.end(), bin.begin(), bin.end());
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(glb.data()), static_cast<std::streamsize>(glb.size()));
    return out ? std::string{} : std::string("could not write " + path.string());
}

} // namespace


namespace {

// The front-most window that takes input, and whether a point inside `name` reaches it.
std::optional<std::string> windowOnTopAndClickable(Driver& d, const std::string& name) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    ImGuiWindow* target = nullptr;
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && (w->Flags & ImGuiWindowFlags_ChildWindow) == 0 &&
            ui::e2e::windowMatches(w->Name, "", name)) {
            target = w;
        }
    }
    if (target == nullptr) {
        return fmt::format("no \"{}\" window is shown", name);
    }
    // Display order: nothing that takes input may be in front of it.
    const int at = g->Windows.index_from_ptr(g->Windows.find(target));
    for (int i = at + 1; i < g->Windows.Size; ++i) {
        ImGuiWindow* w = g->Windows[i];
        if (!w->WasActive || w->Hidden || (w->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_ChildWindow)) != 0 ||
            (w->Flags & ImGuiWindowFlags_NoInputs) != 0 || w->RootWindow == target) {
            continue;
        }
        const ImRect over(w->Pos.x, w->Pos.y, w->Pos.x + w->Size.x, w->Pos.y + w->Size.y);
        if (over.Overlaps(ImRect(target->Pos.x, target->Pos.y, target->Pos.x + target->Size.x, target->Pos.y + target->Size.y))) {
            return fmt::format("\"{}\" is drawn in front of \"{}\"", w->Name, target->Name);
        }
    }
    // A modal other than this one (or one it is nested in) blocks it.
    if (ImGuiWindow* modal = ImGui::GetTopMostPopupModal(); modal != nullptr && modal != target &&
                                                         !ImGui::IsWindowChildOf(target, modal, false, false)) {
        const int mi = g->Windows.index_from_ptr(g->Windows.find(modal));
        if (mi > at) {
            return fmt::format("the modal \"{}\" is above \"{}\" and blocks it", modal->Name, target->Name);
        }
    }
    return std::nullopt;
}

} // namespace

namespace {

// ---- the chat's scroll and message box (ADR-3080..3081) -----------------------------------------------------------------

std::string chatFakeLog(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The text of the newest message the fake Claude was handed ("" when none).
std::string lastUserMessage(Driver& d) {
    std::istringstream in(chatFakeLog(d));
    std::string line;
    std::string last;
    while (std::getline(in, line)) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object() && j.value("event", "") == "user") {
            last = j.value("text", "");
        }
    }
    return last;
}

bool taskRunning(Driver& d) { return d.create() != nullptr && d.create()->model().composerFacts(false).taskRunning; }

T& chatSend(T& t, const std::string& message) {
    return t.step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .type("the message", byId(kThreadWindow, "##message"), message)
        .click("Send", exactly(kThreadWindow, "Send"));
}

// A point over the conversation, above the message box.
std::pair<float, float> overThread(Driver& d) {
    const Item* box = d.find(byId(kThreadWindow, "##message"));
    return box == nullptr ? std::pair<float, float>{300.0f, 200.0f} : std::pair<float, float>{box->rect.x0 + 80.0f, box->rect.y0 - 120.0f};
}

std::string pasteSpec(std::size_t atLeast = 24000) {
    std::string spec = "SPEC-PASTE-MARKER\n";
    for (int i = 0; spec.size() < atLeast; ++i) {
        spec += fmt::format("{}. The scene needs a slow dolly through the {} ridge, with the bass driving the fog density "
                            "and every ninth beat opening a lantern.\n",
                            i, i);
        if (i % 7 == 6) {
            spec += "\n";
        }
    }
    return spec;
}

// ---- a model or effort change (ADR-3082) ---------------------------------------------------------------------------------

// Every launch of the fake Claude: its argv.
std::vector<std::vector<std::string>> fakeStarts(Driver& d) {
    std::vector<std::vector<std::string>> out;
    std::istringstream in(chatFakeLog(d));
    std::string line;
    while (std::getline(in, line)) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object() && j.value("event", "") == "start") {
            out.push_back(j.value("argv", std::vector<std::string>{}));
        }
    }
    return out;
}

std::string argAfter(const std::vector<std::string>& argv, const std::string& flag) {
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == flag) {
            return argv[i + 1];
        }
    }
    return "";
}

std::size_t countEvents(Driver& d, const std::string& event) {
    std::istringstream in(chatFakeLog(d));
    std::string line;
    std::size_t n = 0;
    while (std::getline(in, line)) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        n += j.is_object() && j.value("event", "") == event ? 1 : 0;
    }
    return n;
}

// Settings > Claude > Agents, the orchestrator's Model and Effort chosen by pointer, then Settings closed.
T& chooseOrchestrator(T& t, const std::string& model, const std::string& effort) {
    t.key("Cmd+,", "Cmd+,")
        .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
        .click("Claude", exactly(kSettings, "Claude"))
        .frames("the page", 6)
        .step("scroll to the Agents table",
              [](Driver& d) { return scrollToAgents(d, 0); },
              15.0)
        .frames("settled", 4);
    for (const auto& [column, choice] : {std::pair<const char*, std::string>{"Model", model}, {"Effort", effort}}) {
        t.step(std::string(column) + " combo",
               [column](Driver& d) {
                   const auto [x, y] = modelComboAt(d, 0, column);
                   return x < 0.0f ? StepResult::fail("the combo is not on screen") : d.clickAt(x, y);
               })
            .frames("the list opens", 3)
            .click(choice, exactly("##Combo_", choice))
            .frames("applies", 4);
    }
    return t.step("click Settings' close box",
                  [](Driver& d) {
                      ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
                      if (w == nullptr) {
                          return StepResult::fail("Settings has no window");
                      }
                      if (d.phase() == 0) {
                          const ImGuiStyle& st = ImGui::GetStyle();
                          const ImRect bar = w->TitleBarRect();
                          const float sz = ImGui::GetFontSize();
                          d.setNum("_closeX", bar.Max.x - st.FramePadding.x - sz * 0.5f);
                          d.setNum("_closeY", bar.Min.y + st.FramePadding.y + sz * 0.5f);
                      }
                      return d.clickAt(static_cast<float>(d.num("_closeX")), static_cast<float>(d.num("_closeY")));
                  })
        .waitFor("Settings is closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 3.0);
}

void addModelSwitchTests(std::vector<TestDef>& out) {
    {
        T t("regress.model-switch-next-message", "regress", "a model and effort changed in Settings apply to the next message, resumed, and the chat says so once");
        t.screen("Settings > Claude, Create > thread")
            .component("orchestrator model and effort, session restart, status notice")
            .expect("after a message under Haiku/Low, switching to Sonnet/High launches nothing by itself; the next message "
                    "starts Claude with --model sonnet --effort high and --resume of the same conversation, and the thread "
                    "says \"Model: Haiku -> Sonnet\" and \"Effort: Low -> High\" once each")
            .tag("regress")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); });
        chooseOrchestrator(t, "Haiku", "Low");
        t.step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThreadWindow, "##message"), "MODEL-A hello")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("answered", [](Driver& d) { return lastUserMessage(d).find("MODEL-A") == 0 && !taskRunning(d); },
                     "the first turn to finish", 30.0)
            .check("the first launch used Haiku and Low",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto starts = fakeStarts(d);
                       if (starts.empty() || argAfter(starts.back(), "--model") != "haiku" || argAfter(starts.back(), "--effort") != "low") {
                           return std::string("the first launch was not --model haiku --effort low");
                       }
                       d.setNum("starts", static_cast<double>(starts.size()));
                       return std::nullopt;
                   });
        chooseOrchestrator(t, "Sonnet", "High");
        t.frames("a moment", 30)
            .check("switching alone launches nothing and says nothing",
                   [](Driver& d) -> std::optional<std::string> {
                       if (fakeStarts(d).size() != static_cast<std::size_t>(std::stod(d.vars["starts"]))) {
                           return std::string("Claude was relaunched before any message");
                       }
                       if (!d.create()->noticeLines().empty()) {
                           return std::string("the thread already shows a notice");
                       }
                       return std::nullopt;
                   })
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThreadWindow, "##message"), "MODEL-B hello")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("answered", [](Driver& d) { return lastUserMessage(d).find("MODEL-B") == 0 && !taskRunning(d); },
                     "the second turn to finish", 30.0)
            .frames("settle", 10)
            .check("the new launch has the new model and effort, and resumes the conversation",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto starts = fakeStarts(d);
                       if (starts.size() != static_cast<std::size_t>(std::stod(d.vars["starts"])) + 1) {
                           return fmt::format("{} launches; one more than before was expected", starts.size());
                       }
                       const auto& a = starts[starts.size() - 2];
                       const auto& b = starts.back();
                       if (argAfter(b, "--model") != "sonnet" || argAfter(b, "--effort") != "high") {
                           return fmt::format("the second launch has --model '{}' --effort '{}'", argAfter(b, "--model"), argAfter(b, "--effort"));
                       }
                       const std::string id = argAfter(a, "--session-id");
                       const std::string resume = argAfter(b, "--resume");
                       if (id.empty() || resume.find(id) == std::string::npos) {
                           return fmt::format("--resume '{}' is not the first conversation '{}'", resume, id);
                       }
                       return std::nullopt;
                   })
            .check("the chat says it once",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto lines = d.create()->noticeLines();
                       const auto count = [&](const std::string& s) { return std::count(lines.begin(), lines.end(), s); };
                       if (count("Model: Haiku \xe2\x86\x92 Sonnet") != 1 || count("Effort: Low \xe2\x86\x92 High") != 1 || lines.size() != 2) {
                           std::string all;
                           for (const auto& l : lines) {
                               all += "[" + l + "] ";
                           }
                           return "the notices are " + (all.empty() ? std::string("none") : all);
                       }
                       return std::nullopt;
                   });
        out.push_back(t.take());
    }
    {
        T t("regress.model-switch-mid-turn", "regress", "a model changed while a turn runs does not touch that turn; the next message uses it");
        t.screen("Settings > Claude, Create > thread")
            .component("orchestrator model, running turn, session restart")
            .expect("switching to Opus while a slow turn runs neither kills nor restarts Claude; the turn finishes; "
                    "the next message launches --model opus with --resume, after the notice \"Model: Sonnet -> Opus\" (once)")
            .tag("regress")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); });
        chooseOrchestrator(t, "Sonnet", "High");
        t.step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a slow message", byId(kThreadWindow, "##message"), "MODEL-SLOW go")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("running", [](Driver& d) { return lastUserMessage(d).find("MODEL-SLOW") == 0 && taskRunning(d); },
                     "the slow turn to be running", 30.0)
            .step("note the launches", [](Driver& d) {
                d.setNum("starts", static_cast<double>(fakeStarts(d).size()));
                d.setNum("exits", static_cast<double>(countEvents(d, "exit")));
                d.setNum("notices", static_cast<double>(d.create()->noticeLines().size()));
                return StepResult::done();
            });
        chooseOrchestrator(t, "Opus", "High");
        t.check("the running turn is untouched",
                [](Driver& d) -> std::optional<std::string> {
                    if (!taskRunning(d)) {
                        return std::string("the turn is no longer running; it should still be waiting on its slow second part");
                    }
                    if (fakeStarts(d).size() != static_cast<std::size_t>(std::stod(d.vars["starts"])) ||
                        countEvents(d, "exit") != static_cast<std::size_t>(std::stod(d.vars["exits"])) || countEvents(d, "signal") != 0) {
                        return std::string("Claude was restarted or signalled during the turn");
                    }
                    if (d.create()->noticeLines().size() != static_cast<std::size_t>(std::stod(d.vars["notices"]))) {
                        return std::string("the notice came before the next message");
                    }
                    return std::nullopt;
                })
            .waitFor("the turn ends", [](Driver& d) { return !taskRunning(d); }, "the slow turn to finish", 30.0)
            .check("it finished on the same Claude",
                   [](Driver& d) -> std::optional<std::string> {
                       return fakeStarts(d).size() == static_cast<std::size_t>(std::stod(d.vars["starts"]))
                                  ? std::nullopt
                                  : std::optional<std::string>("Claude was relaunched for the running turn");
                   })
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the next message", byId(kThreadWindow, "##message"), "MODEL-B again")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("answered", [](Driver& d) { return lastUserMessage(d).find("MODEL-B") == 0 && !taskRunning(d); },
                     "the next turn to finish", 30.0)
            .frames("settle", 10)
            .check("Opus, resumed, noticed once",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto starts = fakeStarts(d);
                       if (starts.size() != static_cast<std::size_t>(std::stod(d.vars["starts"])) + 1 ||
                           argAfter(starts.back(), "--model") != "opus" || argAfter(starts.back(), "--resume").empty()) {
                           return std::string("the next launch is not --model opus with --resume");
                       }
                       const auto lines = d.create()->noticeLines();
                       const auto n = std::count(lines.begin(), lines.end(), std::string("Model: Sonnet \xe2\x86\x92 Opus"));
                       return n == 1 ? std::nullopt : std::optional<std::string>(fmt::format("the notice was shown {} times", n));
                   });
        out.push_back(t.take());
    }
}

void addChatTests(std::vector<TestDef>& out) {
    addModelSwitchTests(out);
    out.push_back(
        chatSend(T("regress.chat-follows-reply", "regress", "a long agent reply scrolls Create's chat to its end")
                     .screen("Create > thread")
                     .component("conversation thread")
                     .expect("after the orchestrator's long reply (text, a tool call, more text) lands, the thread sits at its "
                             "bottom with no scrolling by the person")
                     .tag("regress")
                     .step("project", needProject, 20.0),
                 "Stream a long reply please")
            .waitFor("the reply ends", [](Driver& d) { return !taskRunning(d) && lastUserMessage(d).find("Stream a long") == 0; },
                     "the orchestrator to finish", 30.0)
            .frames("settle", 30)
            .check("the thread is at its bottom",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto* c = d.create();
                       if (c->threadScrollMax() < 200.0f) {
                           return fmt::format("the thread only scrolls {:.0f} points: the reply was not long enough to test", c->threadScrollMax());
                       }
                       if (c->threadScrollY() < c->threadScrollMax() - 4.0f) {
                           return fmt::format("the thread is at {:.0f} of {:.0f}: the end of the reply is out of view",
                                              c->threadScrollY(), c->threadScrollMax());
                       }
                       return std::nullopt;
                   })
            .take());

    out.push_back(
        chatSend(T("regress.chat-scrolled-up-stays", "regress", "scrolling up to read leaves the chat alone while the reply grows")
                     .screen("Create > thread")
                     .component("conversation thread")
                     .expect("scrolled up mid-reply, the thread is not pulled back down as more of the reply arrives")
                     .tag("regress")
                     .step("project", needProject, 20.0),
                 "Stream a growing reply please")
            .waitFor("the first part", [](Driver& d) { return taskRunning(d) && d.create()->threadScrollMax() > 300.0f; },
                     "the first part of the reply", 20.0)
            .frames("settle", 20)
            .step("scroll up", [](Driver& d) {
                const auto [x, y] = overThread(d);
                return d.scroll(x, y, 8.0f);
            })
            .waitFor("scrolled up", [](Driver& d) { return d.create()->threadScrollY() < d.create()->threadScrollMax() - 100.0f; },
                     "the thread to scroll up", 5.0)
            .step("note where it is", [](Driver& d) {
                d.setNum("y0", d.create()->threadScrollY());
                d.setNum("max0", d.create()->threadScrollMax());
                return StepResult::done();
            })
            .waitFor("the reply grows", [](Driver& d) { return d.create()->threadScrollMax() > std::stod(d.vars["max0"]) + 100.0; },
                     "more of the reply to arrive", 20.0)
            .waitFor("the reply ends", [](Driver& d) { return !taskRunning(d); }, "the orchestrator to finish", 30.0)
            .frames("settle", 20)
            .check("the view was left where the person put it",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto* c = d.create();
                       if (std::abs(c->threadScrollY() - std::stof(d.vars["y0"])) > 4.0f) {
                           return fmt::format("the thread moved from {} to {:.0f} (bottom {:.0f}) under the person's reading",
                                              d.vars["y0"], c->threadScrollY(), c->threadScrollMax());
                       }
                       return std::nullopt;
                   })
            .take());

    out.push_back(
        T("regress.chat-large-paste", "regress", "a 24,000-character spec pasted into the message box is sent whole")
            .screen("Create > composer")
            .component("message box, paste, Send")
            .expect("Cmd+V puts the whole text in the box (nothing cut at a few thousand bytes), the box grows taller than "
                    "three lines but stays within 40% of the panel, and Send hands the same text to Claude Code")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("copy the spec", [](Driver& d) {
                d.vars["clip0"] = ImGui::GetClipboardText() != nullptr ? ImGui::GetClipboardText() : "";
                ImGui::SetClipboardText(pasteSpec().c_str());
                return StepResult::done();
            })
            .step("three lines to start", [](Driver& d) {
                d.setNum("box0", d.create()->composerBoxHeightNow());
                return StepResult::done();
            })
            .click("the message box", byId(kThreadWindow, "##message"))
            .key("Cmd+V", "Cmd+V")
            .waitFor("pasted", [](Driver& d) { return d.create()->draft().size() > 1000; }, "the paste to land", 10.0)
            .frames("settle", 10)
            .check("the whole spec is in the box, and the box grew",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::string want = pasteSpec();
                       if (d.create()->draft() != want) {
                           return fmt::format("the box holds {} bytes of the {} pasted", d.create()->draft().size(), want.size());
                       }
                       const float h = d.create()->composerBoxHeightNow();
                       const float line = ImGui::GetTextLineHeight();
                       if (h < line * 3.0f + 40.0f) {
                           return fmt::format("the box is {:.0f} points tall: still about three lines ({:.0f} each)", h, line);
                       }
                       if (h > d.windowHeight() * 0.4f + 1.0f) {
                           return fmt::format("the box is {:.0f} points tall: more than 40% of the window", h);
                       }
                       return std::nullopt;
                   })
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("handed over", [](Driver& d) { return lastUserMessage(d).find("SPEC-PASTE-MARKER") == 0; },
                     "Claude Code to be given the spec", 20.0)
            .check("it is the whole spec",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::string got = lastUserMessage(d);
                       const std::string want = pasteSpec();
                       if (got.find(want) == std::string::npos) {
                           return fmt::format("Claude Code was given {} bytes; the paste was {}", got.size(), want.size());
                       }
                       return std::nullopt;
                   })
            .cleanup("the clipboard back", [](Driver& d) {
                ImGui::SetClipboardText(d.vars["clip0"].c_str());
                return StepResult::done();
            })
            .take());

    out.push_back(
        T("regress.chat-huge-paste-responsive", "regress", "a 200 KB spec in the message box stays responsive and is sent whole")
            .screen("Create > composer")
            .component("message box, paste, Send")
            .expect("200,000 characters pasted: the box holds them all, typing and drawing stay under 150 ms a frame "
                    "(the average is written to huge-paste-frame-ms.txt), and Claude Code is handed all of it")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("copy the spec", [](Driver& d) {
                d.vars["clip0"] = ImGui::GetClipboardText() != nullptr ? ImGui::GetClipboardText() : "";
                ImGui::SetClipboardText(pasteSpec(200000).c_str());
                return StepResult::done();
            })
            .click("the message box", byId(kThreadWindow, "##message"))
            .key("Cmd+V", "Cmd+V")
            .waitFor("pasted", [](Driver& d) { return d.create()->draft().size() > 150000; }, "the paste to land", 30.0)
            .step("time sixty frames with it in the box", [](Driver& d) {
                if (d.phase() == 0) {
                    d.vars["ms"] = "0";
                }
                if (d.phase() < 60) {
                    d.vars["ms"] = std::to_string(std::stod(d.vars["ms"]) + ImGui::GetIO().DeltaTime * 1000.0);
                    d.setPhase(d.phase() + 1);
                    return StepResult::running("timing");
                }
                std::ofstream(d.outDir() / "huge-paste-frame-ms.txt") << std::stod(d.vars["ms"]) / 60.0 << "\n";
                d.setNum("avgMs", std::stod(d.vars["ms"]) / 60.0);
                return StepResult::done();
            }, 60.0)
            .check("frames stay responsive",
                   [](Driver& d) -> std::optional<std::string> {
                       const double ms = std::stod(d.vars["avgMs"]);
                       return ms < 150.0 ? std::nullopt : std::optional<std::string>(fmt::format("{:.0f} ms a frame with 200 KB in the box", ms));
                   })
            .check("the whole spec is in the box",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.create()->draft() == pasteSpec(200000)
                                  ? std::nullopt
                                  : std::optional<std::string>(fmt::format("the box holds {} bytes", d.create()->draft().size()));
                   })
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("handed over", [](Driver& d) { return lastUserMessage(d).find("SPEC-PASTE-MARKER") == 0; },
                     "Claude Code to be given the spec", 60.0)
            .check("it is the whole spec",
                   [](Driver& d) -> std::optional<std::string> {
                       return lastUserMessage(d).find(pasteSpec(200000)) != std::string::npos
                                  ? std::nullopt
                                  : std::optional<std::string>(fmt::format("Claude Code was given {} bytes", lastUserMessage(d).size()));
                   })
            .cleanup("the clipboard back", [](Driver& d) {
                ImGui::SetClipboardText(d.vars["clip0"].c_str());
                return StepResult::done();
            })
            .take());

    out.push_back(
        T("regress.save-while-typing", "regress", "Cmd+S saves the project while the message box has the keyboard")
            .screen("Create > composer")
            .component("message box, Save")
            .expect("with an unsent draft in the message box and the box still focused, Cmd+S writes the project (no "
                    "longer edited) and the draft stays in the box, unsent")
            .tag("regress")
            .step("project", needProject, 20.0)
            .check("the project has a file", [](Driver& d) -> std::optional<std::string> {
                if (d.projectFile().empty() || !std::filesystem::exists(d.projectFile())) {
                    return std::string("the open project has no file to save to");
                }
                return std::nullopt;
            })
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("an edit (field of view 43.5)",
                  [](Driver& d) {
                      std::string err;
                      d.vars["fov0"] = d.callTool("parameter.get", {{"paths", nlohmann::json::array({"camera/fov"})}}).dump();
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 43.5}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("edited", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0)
            .click("the message box", byId(kThreadWindow, "##message"))
            .step("type a draft", [](Driver& d) { return d.typeText("half a thought"); })
            .check("the box has the keyboard", [](Driver&) -> std::optional<std::string> {
                return ImGui::GetIO().WantTextInput ? std::nullopt
                                                    : std::optional<std::string>("the message box lost the keyboard");
            })
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Cmd+S to save while typing", 10.0)
            .check("the draft is still in the box, unsent", [](Driver& d) -> std::optional<std::string> {
                return d.create()->draft().find("half a thought") != std::string::npos
                           ? std::nullopt
                           : std::optional<std::string>("the box holds '" + d.create()->draft() + "'");
            })
            // The draft cleared as a person would (setDraft would hand the box the keyboard again).
            .cleanup("select the draft", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete it", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("the edit back", [](Driver& d) {
                // Let go of the message box, so the next test's keys reach what it points at.
                ImGui::ClearActiveID();
                ImGui::SetWindowFocus(nullptr);
                // The field of view as it was: the first number in parameter.get's answer.
                std::function<const nlohmann::json*(const nlohmann::json&)> firstNumber =
                    [&](const nlohmann::json& j) -> const nlohmann::json* {
                    if (j.is_number()) {
                        return &j;
                    }
                    if (j.is_structured()) {
                        for (const auto& x : j) {
                            if (const nlohmann::json* n = firstNumber(x)) {
                                return n;
                            }
                        }
                    }
                    return nullptr;
                };
                const nlohmann::json was = nlohmann::json::parse(d.vars["fov0"], nullptr, false);
                if (const nlohmann::json* n = firstNumber(was)) {
                    (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", *n}});
                }
                std::string err;
                (void)d.callTool("project.save", nlohmann::json::object(), &err);
                return err.empty() ? StepResult::done() : StepResult::fail("project.save refused: " + err);
            })
            .take());
}

} // namespace

void addRegressTests(std::vector<TestDef>& out) {
    addChatTests(out);
    // 5. Settings opened from the New Project sheet was under the sheet, dimmed and unclickable (fixed, ADR-2661).
    out.push_back(
        T("regress.settings-over-new-project", "regress", "Settings opened over the New Project sheet is on top and usable")
            .home()
            .screen("Home > New Project")
            .component("Settings, New Project sheet")
            .expect("with New Project up, Settings (from the sheet, or Cmd+,) appears in front of it and takes clicks; "
                    "closing Settings returns to the sheet")
            .tag("smoke")
            .tag("regress")
            .step("Home", [](Driver& d) {
                return d.projectOpen() ? StepResult::skip("needs Home (run without --project)") : StepResult::done();
            })
            .click("New Project...", exactly(kHome, "New Project..."))
            .waitFor("the sheet is up", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
            .key("Cmd+, (Settings)", "Cmd+,")
            .frames("let it open if it will", 6)
            .step("if Settings opened, it is on top",
                  [](Driver& d) {
                      if (!d.windowOpen(kSettings)) {
                          return StepResult::done("Cmd+, waits while the sheet is up");
                      }
                      if (auto p = windowOnTopAndClickable(d, kSettings)) {
                          return StepResult::fail("Cmd+, opened Settings behind the sheet: " + *p);
                      }
                      return StepResult::done("Cmd+, opened Settings on top");
                  })
            .step("open Settings as the sheet's link does",
                  [](Driver& d) {
                      if (!d.windowOpen(kSettings)) {
                          d.openSettingsFromSheet();
                      }
                      return StepResult::done();
                  })
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .check("Settings is in front", [](Driver& d) { return windowOnTopAndClickable(d, kSettings); })
            .capture("regress-settings-over-new-project")
            .hover("the pointer reaches a control inside Settings", exactly(kSettings, "Rendering"))
            .key("Escape closes Settings", "Escape")
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 3.0)
            .check("the sheet is still up", [](Driver& d) -> std::optional<std::string> {
                if (!d.windowOpen(kNewProject)) {
                    return std::string("closing Settings closed the New Project sheet too");
                }
                return std::nullopt;
            })
            .click("Cancel the sheet", exactly(kNewProject, "Cancel"))
            .waitFor("the sheet closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
            .take());

    // 1. Clicking the picture in Create's result viewer to pin a note did nothing: the stage's InvisibleButton becomes
    //    active on the press, so the notes' IsWindowHovered() check is false on exactly the frame the click lands.
    out.push_back(
        T("regress.notes-pin-click", "regress", "a click on the Create result viewer's picture opens a note there")
            .screen("Create > Results viewer")
            .component("result viewer, notes")
            .expect("with a still in the viewer, Cmd held and one left click on the picture opens the inline note field at that point")
            .tag("smoke")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a still to review (render.capture into the project)",
                  [](Driver& d) {
                      std::string err;
                      const auto r = d.callTool("render.capture", {{"path", "renders/e2e-pin.png"},
                                                                   {"time", 1.0},
                                                                   {"history", "seek"},
                                                                   {"width", 480},
                                                                   {"height", 270}},
                                                &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.capture refused: " + err);
                      }
                      return StepResult::done();
                  },
                  60.0)
            .waitFor("the viewer shows it as A",
                     [](Driver& d) { return d.create() != nullptr && !d.create()->viewer().state().a.empty(); },
                     "a result in the viewer (Results lists outputs again within 15 s)", 40.0)
            .frames("the picture loads", 30)
            .capture("regress-notes-pin-before")
            .step("Cmd + click the picture", [](Driver& d) {
                const Item* stage = d.find(byId("###create.results", "##stage"));
                return stage == nullptr ? StepResult::fail("no stage")
                                        : d.cmdClickAt(stage->centre().x, stage->centre().y);
            })
            .frames("let the field open", 6)
            .check("the note field opened", [](Driver& d) -> std::optional<std::string> {
                if (d.create() != nullptr && d.create()->notes().composing()) {
                    return std::nullopt;
                }
                return std::string("a left click on the picture opened no note field (nothing happened)");
            })
            .key("Escape leaves the field", "Escape")
            .take());

    // ADR-2730: a clip plays and is noted in Create's viewer like a still. Everything by pointer and keyboard.
    out.push_back(
        T("regress.clip-review", "regress", "a rendered clip plays, steps, scrubs and takes a note on its frame in Create's viewer")
            .screen("Create > Results viewer")
            .component("result viewer, clip player, notes")
            .expect("clicking a clip card shows it in the viewer; play and pause, a frame step, the slider and Space/Left/Right "
                    "move the playhead and the picture follows; a note made on a frame shows only on that frame")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a still, then a clip (render.capture, render.start into the project)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("render.capture", {{"path", "renders/e2e-clip-still.png"},
                                                          {"time", 1.0},
                                                          {"history", "seek"},
                                                          {"width", 320},
                                                          {"height", 180}},
                                       &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.capture refused: " + err);
                      }
                      return StepResult::done();
                  },
                  60.0)
            .waitFor("the viewer shows the still",
                     [](Driver& d) { return d.create() != nullptr && !d.create()->viewer().state().a.empty(); },
                     "a result in the viewer", 40.0)
            .step("render a one-second clip",
                  [](Driver& d) {
                      std::string err;
                      const auto r = d.callTool("render.start", {{"range", "0:1"},
                                                                 {"fps", 12},
                                                                 {"width", 256},
                                                                 {"height", 144},
                                                                 {"output", "video"},
                                                                 {"path", "renders/e2e-clip.mp4"},
                                                                 {"history", "seek"}},
                                                &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.start refused: " + err);
                      }
                      d.vars["clipJob"] = r.value("job", std::string{});
                      return StepResult::done();
                  },
                  60.0)
            .waitFor("Results lists both",
                     [](Driver& d) { return d.present(byId("###create.results", "##card")) && d.find(withIndex(byId("###create.results", "##card"), 1)) != nullptr; },
                     "two cards in the rail (the rail is listed again within 15 s)", 90.0)
            // The window keeps running while the clip renders (it no longer waits for the job), so the clip's card can be
            // in the rail before its file is written: click it once the render has finished.
            .waitFor("the clip rendered",
                     [](Driver& d) {
                         std::string err;
                         const auto r = d.callTool("job.status", {{"id", d.vars["clipJob"]}}, &err);
                         return err.empty() && r.value("state", "") == "succeeded";
                     },
                     "the clip's render job to succeed", 90.0)
            .waitFor("the clip's card shows its picture",
                     [](Driver& d) {
                         if (d.create() == nullptr) {
                             return false;
                         }
                         for (const auto& [job, ready] : d.create()->thumbsDrawn()) {
                             if (ready && job.find(d.vars["clipJob"]) != std::string::npos) {
                                 return true;
                             }
                         }
                         return false;
                     },
                     "the finished clip's card drawn with its thumbnail (the rail listed again)", 30.0)
            .frames("the rail settles", 10)
            .click("click the clip's card", withIndex(byId("###create.results", "##card"), 0))
            .waitFor("the clip is the viewer's A",
                     [](Driver& d) {
                         return d.create() != nullptr && !d.create()->viewer().state().a.empty() &&
                                d.create()->viewer().clip() != nullptr && d.create()->viewer().clip()->frames() == 12 &&
                                d.create()->viewer().clip()->settled();
                     },
                     "the clip shown, its first frame decoded (is the clip's card the first in the rail?)", 30.0)
            .capture("clip-paused")
            .click("step forward", byId("###create.results", "##clip-forward"))
            .waitFor("frame 1 shown",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->frame() == 1 && c->settled(); },
                     "the playhead on frame 1 with its picture", 10.0)
            .click("play", byId("###create.results", "##clip-play"))
            .waitFor("it advances",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->frame() >= 4; },
                     "the playhead moving", 10.0)
            .click("pause", byId("###create.results", "##clip-play"))
            .check("paused", [](Driver& d) -> std::optional<std::string> {
                auto* c = d.create()->viewer().clip();
                return c != nullptr && !c->playing() ? std::nullopt : std::optional<std::string>("the play button did not pause");
            })
            .step("drag the slider to its middle",
                  [](Driver& d) {
                      const ui::workspace::ViewRect r = d.create()->viewer().transportRects().scrub;
                      if (r.w < 20.0f) {
                          return StepResult::fail("the slider is not drawn");
                      }
                      return d.drag(r.x + 2.0f, r.y + r.h * 0.5f, r.x + r.w * 0.5f, r.y + r.h * 0.5f, 10);
                  },
                  10.0)
            .waitFor("the picture is the slider's frame",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return c != nullptr && c->settled() && c->frame() >= c->frames() / 2 - 1 && c->frame() <= c->frames() / 2 + 1;
                     },
                     "the playhead near the middle", 10.0)
            .capture("clip-mid-scrub")
            .step("pointer over the picture",
                  [](Driver& d) {
                      const auto& panes = d.create()->viewer().panes();
                      if (panes.empty()) {
                          return StepResult::fail("no pane");
                      }
                      d.setNum("_clipFrame", static_cast<double>(d.create()->viewer().clip()->frame()));
                      return d.moveTo(panes.front().pane.x + panes.front().pane.w * 0.9f, panes.front().pane.y + 20.0f);
                  })
            .key("Right steps a frame", "Right")
            .waitFor("frame + 1",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && static_cast<double>(c->frame()) == d.num("_clipFrame") + 1.0; },
                     "Right moved the playhead one frame", 10.0)
            .key("Left steps back", "Left")
            .waitFor("frame back",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && static_cast<double>(c->frame()) == d.num("_clipFrame"); },
                     "Left moved it back", 10.0)
            .key("Space plays", "Space")
            .waitFor("playing",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->playing(); },
                     "Space started the clip", 10.0)
            .key("Space pauses", "Space")
            .waitFor("paused again",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && !c->playing(); },
                     "Space did not pause", 10.0)
            .step("seek to frame 2 (the first frames are cheap to step to)",
                  [](Driver& d) {
                      d.create()->viewer().clip()->seek(2);
                      return StepResult::done();
                  })
            .waitFor("frame 2 shown",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 2; },
                     "the playhead on frame 2", 10.0)
            .step("click the picture to pin a note",
                  [](Driver& d) {
                      const auto& panes = d.create()->viewer().panes();
                      if (panes.empty() || !panes.front().ready) {
                          return StepResult::fail("no picture");
                      }
                      const auto& im = panes.front().image;
                      return d.cmdClickAt(im.x + im.w * 0.4f, im.y + im.h * 0.5f);
                  })
            .frames("let the field open", 6)
            .step("type the words",
                  [](Driver& d) { return d.create()->notes().composing() ? d.typeText("flicker on this frame") : StepResult::fail("no note field opened on the clip"); })
            .key("Enter adds it", "Enter")
            .frames("settle", 6)
            .capture("clip-note-shown")
            .check("the note holds the frame", [](Driver& d) -> std::optional<std::string> {
                const auto live = d.create()->model().notes().live();
                if (live.size() != 1) {
                    return fmt::format("{} notes, expected 1", live.size());
                }
                if (!live.front()->outputFrame || *live.front()->outputFrame != 2) {
                    return std::string("the note does not carry the clip's frame 2");
                }
                return std::nullopt;
            })
            .cleanup("Escape", [](Driver& d) { return d.key("Escape"); })
            .take());

    // ADR-2730 (playback): the owner found a rendered 1080p60 clip choppy in the viewer. A clip rendered here at 1920x1080
    // and 60 fps plays for three seconds of the real clock by the play button: nine in ten of the frames its clock passed
    // must reach the screen and the playhead must keep the clock. A machine loaded past its cores (other agents'
    // builds) gets half, written in the report with the load: the floor that still catches a player that stalls or
    // plays in slow motion. A step and a slider seek still land on their frame.
    out.push_back(
        T("regress.clip-playback-rate", "regress", "a 1080p60 clip plays at its own frame rate in Create's viewer")
            .screen("Create > Results viewer")
            .component("clip player")
            .expect("played for three seconds, a rendered 1920x1080 60 fps clip shows at least 90% of the frames its clock "
                    "passed (50% when the load average is above the core count), the playhead is within a tenth of a second "
                    "of the clock, and Right and a slider drag land on their frame")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("render a four-second 1080p60 clip",
                  [](Driver& d) {
                      std::string err;
                      const auto r = d.callTool("render.start", {{"range", "0:4"},
                                                                 {"fps", 60},
                                                                 {"width", 1920},
                                                                 {"height", 1080},
                                                                 {"output", "video"},
                                                                 {"path", "renders/e2e-clip-1080p60.mp4"},
                                                                 {"history", "seek"}},
                                                &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.start refused: " + err);
                      }
                      d.vars["clipJob"] = r.value("job", std::string{});
                      return StepResult::done();
                  },
                  60.0)
            .waitFor("the clip is a card in Results",
                     [](Driver& d) {
                         for (const auto& g : d.create()->results()) {
                             for (const auto& c : g.cards) {
                                 if (c.job == d.vars["clipJob"] && c.present && !c.video.empty()) {
                                     return true;
                                 }
                             }
                         }
                         return false;
                     },
                     "the render finished and its card listed", 900.0)
            .click("click the clip's card", withIndex(byId("###create.results", "##card"), 0))
            .waitFor("the clip is open on its first frame",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return c != nullptr && c->file().filename() == "e2e-clip-1080p60.mp4" && c->frames() == 240 &&
                                c->width() == 1920 && c->settled();
                     },
                     "the 1080p60 clip in the viewer, frame 0 decoded (is its card the first in the rail?)", 30.0)
            .click("play", byId("###create.results", "##clip-play"))
            .step("play three seconds",
                  [](Driver& d) {
                      auto* c = d.create()->viewer().clip();
                      if (c == nullptr || !c->playing()) {
                          return StepResult::fail("the play button did not start the clip");
                      }
                      const double now = ImGui::GetTime();
                      if (d.phase() == 0) {
                          d.setPhase(1);
                          d.setNum("_t0", now);
                          d.setNum("_f0", static_cast<double>(c->frame()));
                          d.setNum("_last", static_cast<double>(c->shownFrame()));
                          d.setNum("_shown", 0.0);
                          d.setNum("_repeats", 0.0);
                          d.vars["_dts"].clear();
                          return StepResult::running();
                      }
                      d.vars["_dts"] += fmt::format("{:.3f} ", ImGui::GetIO().DeltaTime * 1000.0);
                      // A frame reaches the screen when the picture changes (one at most a UI frame).
                      if (static_cast<double>(c->shownFrame()) != d.num("_last")) {
                          d.setNum("_shown", d.num("_shown") + 1.0);
                          d.setNum("_last", static_cast<double>(c->shownFrame()));
                      } else {
                          d.setNum("_repeats", d.num("_repeats") + 1.0);
                      }
                      if (now - d.num("_t0") < 3.0) {
                          return StepResult::running();
                      }
                      d.setNum("_elapsed", now - d.num("_t0"));
                      d.setNum("_f1", static_cast<double>(c->frame()));
                      return StepResult::done();
                  },
                  20.0)
            .click("pause", byId("###create.results", "##clip-play"))
            .check("the clip kept its rate", [](Driver& d) -> std::optional<std::string> {
                std::vector<double> dts;
                std::istringstream in(d.vars["_dts"]);
                for (double v = 0.0; in >> v;) {
                    dts.push_back(v);
                }
                std::sort(dts.begin(), dts.end());
                const double p50 = dts.empty() ? 0.0 : dts[dts.size() / 2];
                const double p95 = dts.empty() ? 0.0 : dts[dts.size() * 95 / 100];
                const double worst = dts.empty() ? 0.0 : dts.back();
                double load[3] = {0.0, 0.0, 0.0};
                getloadavg(load, 3);
                const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
                const bool loaded = load[0] > static_cast<double>(cores);
                const double elapsed = d.num("_elapsed");
                const double expected = elapsed * 60.0;
                const double shown = d.num("_shown");
                const double moved = d.num("_f1") - d.num("_f0");
                const double floor = loaded ? 0.5 : 0.9;
                const std::string facts =
                    fmt::format("{:.2f} s played: {:.0f} of {:.0f} frames shown ({:.0f}%), {:.0f} UI frames with no new picture, playhead moved {:.0f}; "
                                "UI frame p50 {:.1f} ms, p95 {:.1f} ms, worst {:.1f} ms; load {:.0f} on {} cores",
                                elapsed, shown, expected, 100.0 * shown / std::max(1.0, expected), d.num("_repeats"), moved,
                                p50, p95, worst, load[0], cores);
                d.note(facts);
                d.timing("1080p60 clip: UI frame while playing (p50)", p50, static_cast<int>(dts.size()), 1000.0 / 60.0, worst);
                if (std::abs(moved - expected) > 6.0) {
                    return "the playhead left the clip's clock: " + facts;
                }
                if (shown < floor * expected) {
                    return fmt::format("fewer than {:.0f}% of the frames reached the screen: ", floor * 100.0) + facts;
                }
                return std::nullopt;
            })
            .step("pointer over the picture",
                  [](Driver& d) {
                      const auto& panes = d.create()->viewer().panes();
                      if (panes.empty()) {
                          return StepResult::fail("no pane");
                      }
                      return d.moveTo(panes.front().pane.x + panes.front().pane.w * 0.9f, panes.front().pane.y + 20.0f);
                  })
            .waitFor("paused on a frame",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         if (c == nullptr || c->playing() || !c->settled()) {
                             return false;
                         }
                         d.setNum("_clipFrame", static_cast<double>(c->frame()));
                         return true;
                     },
                     "the pause landed and its frame was decoded", 10.0)
            .key("Right steps a frame", "Right")
            .waitFor("frame + 1 shown",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return c != nullptr && c->settled() && static_cast<double>(c->shownFrame()) == d.num("_clipFrame") + 1.0;
                     },
                     "Right moved the playhead one frame and its picture followed", 10.0)
            .step("drag the slider to three quarters",
                  [](Driver& d) {
                      const ui::workspace::ViewRect r = d.create()->viewer().transportRects().scrub;
                      if (r.w < 20.0f) {
                          return StepResult::fail("the slider is not drawn");
                      }
                      d.setNum("_seekTo", std::round(0.75 * 239.0));
                      return d.drag(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.x + r.w * 0.75f, r.y + r.h * 0.5f, 10);
                  },
                  10.0)
            .waitFor("the slider's frame shown",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return c != nullptr && c->settled() && std::abs(static_cast<double>(c->shownFrame()) - d.num("_seekTo")) <= 1.0;
                     },
                     "the picture is the frame three quarters in", 15.0)
            .cleanup("Escape", [](Driver& d) { return d.key("Escape"); })
            .cleanup("the rail back at its top", [](Driver& d) {
                if (d.create() != nullptr) {
                    d.create()->resetResultsScroll();
                }
                return StepResult::done();
            })
            .take());

    // A reference picture the agent kept in the project (reference.fetch_image, reference.board) is a card in Create's
    // rail like a render: it shows where it came from, opens in the viewer, and takes a note on its picture.
    out.push_back(
        T("regress.reference-card", "regress", "a fetched reference picture is a result card that opens and takes a note")
            .screen("Create > Results")
            .component("result card, result viewer, notes")
            .expect("an image saved under the project's references/web with its source note is a card labelled Reference "
                    "with the host it came from; a board in references/boards is one too; a click on the card shows it in "
                    "the viewer, and a click on the picture then types and adds a note that stays on that picture")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a fetched image and a board in the project's references",
                  [](Driver& d) {
                      const std::filesystem::path refs = d.projectFile().parent_path() / "references";
                      std::error_code ec;
                      std::filesystem::create_directories(refs / "web", ec);
                      std::filesystem::create_directories(refs / "boards", ec);
                      std::vector<std::uint8_t> px(96 * 54 * 4, 255);
                      for (std::size_t i = 0; i < px.size(); i += 4) {
                          px[i] = static_cast<std::uint8_t>((i / 4) % 96 * 2);
                          px[i + 1] = static_cast<std::uint8_t>((i / 4) / 96 * 4);
                          px[i + 2] = 120;
                      }
                      if (!assets::writePng(refs / "web" / "e2e-ref.png", 96, 54, px) ||
                          !assets::writePng(refs / "boards" / "e2e-board.png", 96, 54, px)) {
                          return StepResult::fail("could not write the pictures");
                      }
                      std::ofstream(refs / "web" / "e2e-ref.source.json")
                          << nlohmann::json{{"url", "https://photos.example.org/p/42"},
                                            {"finalUrl", "https://img.example.org/p/42.jpg"},
                                            {"fetchedAt", "2026-12-08T10:00:30Z"}}.dump();
                      std::ofstream(refs / "boards" / "e2e-board.source.json")
                          << nlohmann::json{{"board", true}, {"fetchedAt", "2026-12-08T10:00:40Z"},
                                            {"members", nlohmann::json::array({"a", "b"})}}.dump();
                      return StepResult::done();
                  })
            .waitFor("both are cards in the rail",
                     [](Driver& d) {
                         if (d.create() == nullptr) {
                             return false;
                         }
                         int found = 0;
                         for (const auto& g : d.create()->results()) {
                             for (const auto& c : g.cards) {
                                 found += (c.job == "ref:references/web/e2e-ref.png" && c.reference &&
                                           c.source == "img.example.org") ||
                                          (c.job == "ref:references/boards/e2e-board.png" && c.reference &&
                                           c.source == "Board of 2");
                             }
                         }
                         return found == 2;
                     },
                     "a Reference card for the fetched image (img.example.org) and one for the board", 20.0)
            .step("scroll the rail down to the card, as a person does (earlier results may fill it)",
                  [](Driver& d) {
                      // The rail scrolls: the wheel over its cards brings the lowest group, where a reference with no
                      // iteration lands, into view.
                      const auto cards = d.items().findAll(Query{"###create.results", "##card", true, true, 0, true});
                      if (cards.empty()) {
                          return StepResult::fail("no card is in sight to scroll the rail from");
                      }
                      const ImVec2 c = cards.front()->centre();
                      return d.scroll(c.x, c.y, -30.0f, 6);
                  })
            .frames("the rail settles", 6)
            .step("click the fetched image's card",
                  [](Driver& d) {
                      int index = 0;
                      for (const auto& g : d.create()->results()) {
                          for (const auto& c : g.cards) {
                              if (c.job == "ref:references/web/e2e-ref.png") {
                                  // The registry counts only the cards in sight: drop those scrolled away above it.
                                  const auto all = d.items().findAll(Query{"###create.results", "##card", true, true, 0, false});
                                  int above = 0;
                                  for (int i = 0; i < index && i < static_cast<int>(all.size()); ++i) {
                                      above += all[static_cast<std::size_t>(i)]->reachable() ? 0 : 1;
                                  }
                                  return d.click(withIndex(byId("###create.results", "##card"), index - above));
                              }
                              ++index;
                          }
                      }
                      return StepResult::fail("the card is not in the rail");
                  })
            .waitFor("the viewer shows it as A",
                     [](Driver& d) { return d.create()->viewer().state().a == "ref:references/web/e2e-ref.png"; },
                     "the reference picture in the viewer (the click on its card)", 10.0)
            .frames("the picture loads", 30)
            .click("show one picture, not a comparison", exactly("###create.results", "Single"))
            .frames("let the pane settle", 6)
            .step("Cmd + click the picture", [](Driver& d) {
                const Item* stage = d.find(byId("###create.results", "##stage"));
                return stage == nullptr ? StepResult::fail("no stage")
                                        : d.cmdClickAt(stage->centre().x, stage->centre().y);
            })
            .frames("let the field open", 6)
            .step("type the words",
                  [](Driver& d) {
                      return d.create()->notes().composing() ? d.typeText("more moss, less light")
                                                             : StepResult::fail("a click on the reference picture opened no note field");
                  })
            .key("Enter adds it", "Enter")
            .frames("settle", 6)
            .check("the note is on the reference picture",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto live = d.create()->model().notes().live();
                       for (const auto* n : live) {
                           if (n->outputJob == "ref:references/web/e2e-ref.png") {
                               return std::nullopt;
                           }
                       }
                       return fmt::format("{} notes, none on the reference picture", live.size());
                   })
            .cleanup("remove the pictures",
                     [](Driver& d) {
                         std::error_code ec;
                         const std::filesystem::path refs = d.projectFile().parent_path() / "references";
                         std::filesystem::remove(refs / "web" / "e2e-ref.png", ec);
                         std::filesystem::remove(refs / "web" / "e2e-ref.source.json", ec);
                         std::filesystem::remove(refs / "boards" / "e2e-board.png", ec);
                         std::filesystem::remove(refs / "boards" / "e2e-board.source.json", ec);
                         return StepResult::done();
                     })
            .take());

    // A render of one picture (render.start over a one-frame range, PNG frames) is a still in Results: it opens in the
    // viewer as a picture with no transport (the filters are checked on the cards themselves, in the unit tests).
    out.push_back(
        T("regress.one-frame-render-is-a-still", "regress", "a render of one PNG is a still, not a clip")
            .screen("Create > Results")
            .component("result card, result viewer")
            .expect("a render.start of one frame as PNG is a card named for its folder that is a still, and a click on it "
                    "opens the picture in the viewer with no clip loaded")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("render one frame as PNG",
                  [](Driver& d) {
                      std::string err;
                      const auto r = d.callTool("render.start", {{"range", "0:0.05"},
                                                                 {"fps", 12},
                                                                 {"width", 256},
                                                                 {"height", 144},
                                                                 {"output", "png"},
                                                                 {"path", "renders/e2e-one-frame"},
                                                                 {"history", "seek"}},
                                                &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.start refused: " + err);
                      }
                      d.vars["oneFrameJob"] = r.value("job", std::string{});
                      return StepResult::done();
                  },
                  90.0)
            .waitFor("the render is a card in Results",
                     [](Driver& d) {
                         if (d.create() == nullptr) {
                             return false;
                         }
                         for (const auto& g : d.create()->results()) {
                             for (const auto& c : g.cards) {
                                 if (c.job == d.vars["oneFrameJob"] && c.present && !c.image.empty()) {
                                     return true;
                                 }
                             }
                         }
                         return false;
                     },
                     "the one-frame render listed (within 15 s of finishing)", 120.0)
            .check("it is a still named for its folder, with nothing to play",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const auto& g : d.create()->results()) {
                           for (const auto& c : g.cards) {
                               if (c.job == d.vars["oneFrameJob"]) {
                                   if (c.kind != ui::workspace::ResultKind::Still) {
                                       return "the card is a clip";
                                   }
                                   if (!c.video.empty() || c.sequence) {
                                       return "the card has something to play";
                                   }
                                   return c.title == "e2e-one-frame" ? std::nullopt
                                                                     : std::optional<std::string>("title is " + c.title);
                               }
                           }
                       }
                       return "no card";
                   })
            .click("show one picture, not a comparison", exactly("###create.results", "Single"))
            .step("click its card",
                  [](Driver& d) {
                      int index = 0;
                      for (const auto& g : d.create()->results()) {
                          for (const auto& c : g.cards) {
                              if (c.job == d.vars["oneFrameJob"]) {
                                  const auto all = d.items().findAll(Query{"###create.results", "##card", true, true, 0, false});
                                  int above = 0;
                                  for (int i = 0; i < index && i < static_cast<int>(all.size()); ++i) {
                                      above += all[static_cast<std::size_t>(i)]->reachable() ? 0 : 1;
                                  }
                                  return d.click(withIndex(byId("###create.results", "##card"), index - above));
                              }
                              ++index;
                          }
                      }
                      return StepResult::fail("the card is not in the rail");
                  })
            .waitFor("the viewer shows it as a picture",
                     [](Driver& d) {
                         return d.create()->viewer().state().a == d.vars["oneFrameJob"] && d.create()->viewer().clip() == nullptr;
                     },
                     "the one-frame render open in the viewer as a picture (no clip)", 10.0)
            .cleanup("remove the frame",
                     [](Driver& d) {
                         std::error_code ec;
                         std::filesystem::remove_all(d.projectFile().parent_path() / "renders" / "e2e-one-frame", ec);
                         return StepResult::done();
                     })
            .take());

    // With more result cards than the thumbnail cache has slots, every card asked for its picture every frame, scrolled out
    // of sight or not, so the cache evicted what was on screen and the thumbnails flickered between the picture and the icon.
    {
        struct Watch {
            std::map<std::string, bool> seenReady;
            std::vector<std::string> flips;
            int frame = 0;
        };
        const auto watch = std::make_shared<Watch>();
        const auto reset = [watch](Driver&) {
            *watch = Watch{};
            return StepResult::done();
        };
        const auto monitor = [watch](Driver& d) {
            if (d.create() == nullptr) {
                return StepResult::fail("no Create workspace");
            }
            for (const auto& [job, ready] : d.create()->thumbsDrawn()) {
                if (ready) {
                    watch->seenReady[job] = true;
                } else if (watch->seenReady.count(job) != 0 && watch->seenReady[job]) {
                    watch->flips.push_back(job + " (frame " + std::to_string(watch->frame) + ")");
                    watch->seenReady[job] = false;
                }
            }
            return ++watch->frame < 60 ? StepResult::running("watching the thumbnails") : StepResult::done();
        };
        const auto verdict = [watch](Driver& d) -> std::optional<std::string> {
            const auto& now = d.create()->thumbsDrawn();
            if (now.size() < 2) {
                return "only " + std::to_string(now.size()) + " cards are on screen; the rail is not showing the grid";
            }
            if (!watch->flips.empty()) {
                std::string s = std::to_string(watch->flips.size()) + " thumbnails went from the picture back to the icon, first " +
                                watch->flips.front();
                return s;
            }
            std::size_t ready = 0;
            for (const auto& [job, ok] : now) {
                ready += ok ? 1 : 0;
            }
            if (ready != now.size()) {
                return std::to_string(now.size() - ready) + " of " + std::to_string(now.size()) +
                       " visible cards still show the icon after the thumbnails had time to load";
            }
            return std::nullopt;
        };
        out.push_back(
            T("regress.results-thumbnails-steady", "regress",
              "with more result cards than the thumbnail cache has slots, a visible thumbnail stays a picture")
                .screen("Create > Results")
                .component("result card, image cache")
                .expect("120 pictures in the project's references/web: once a visible card shows its picture it keeps it, "
                        "and so do the cards that scroll into view")
                .tag("real-input")
                .tag("regress")
                .step("project", needProject, 20.0)
                .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
                .step("120 small pictures in references/web",
                      [](Driver& d) {
                          const std::filesystem::path web = d.projectFile().parent_path() / "references" / "web";
                          std::error_code ec;
                          std::filesystem::create_directories(web, ec);
                          for (int n = 0; n < 120; ++n) {
                              std::vector<std::uint8_t> px(64 * 36 * 4, 255);
                              for (std::size_t i = 0; i < px.size(); i += 4) {
                                  px[i] = static_cast<std::uint8_t>((n * 37) % 256);
                                  px[i + 1] = static_cast<std::uint8_t>((i / 4) % 64 * 4);
                                  px[i + 2] = static_cast<std::uint8_t>((n * 91) % 256);
                              }
                              if (!assets::writePng(web / fmt::format("e2e-thumb-{:03d}.png", n), 64, 36, px)) {
                                  return StepResult::fail("could not write the pictures");
                              }
                          }
                          return StepResult::done();
                      })
                .waitFor("all 120 are cards in the rail",
                         [](Driver& d) {
                             if (d.create() == nullptr) {
                                 return false;
                             }
                             int found = 0;
                             for (const auto& g : d.create()->results()) {
                                 for (const auto& c : g.cards) {
                                     found += c.reference && c.job.rfind("ref:references/web/e2e-thumb-", 0) == 0;
                                 }
                             }
                             return found == 120;
                         },
                         "120 Reference cards", 20.0)
                .step("the rail at its top", [](Driver& d) {
                    d.create()->resetResultsScroll();
                    return StepResult::done();
                })
                .frames("the thumbnails load", 150)
                .step("start watching", reset)
                .step("watch 60 frames", monitor, 20.0)
                .check("the thumbnails on screen stayed pictures", verdict)
                .step("scroll the rail with the wheel, as a person does",
                      [](Driver& d) {
                          const auto cards = d.items().findAll(Query{"###create.results", "##card", true, true, 0, true});
                          if (cards.empty()) {
                              return StepResult::fail("no card is in sight to scroll the rail from");
                          }
                          const ImVec2 c = cards.front()->centre();
                          return d.scroll(c.x, c.y, -12.0f, 6);
                      })
                .check("the rail moved", [](Driver& d) -> std::optional<std::string> {
                    return d.create()->resultsScrollY() > 100.0f ? std::nullopt
                                                                 : std::optional<std::string>("the wheel did not scroll the rail");
                })
                .frames("the new cards load", 150)
                .step("start watching again", reset)
                .step("watch 60 frames again", monitor, 20.0)
                .check("the thumbnails scrolled into view stayed pictures", verdict)
                .cleanup("the pictures removed, the rail back at its top",
                         [](Driver& d) {
                             std::error_code ec;
                             const std::filesystem::path web = d.projectFile().parent_path() / "references" / "web";
                             for (int n = 0; n < 120; ++n) {
                                 std::filesystem::remove(web / fmt::format("e2e-thumb-{:03d}.png", n), ec);
                             }
                             if (d.create() != nullptr) {
                                 d.create()->resetResultsScroll();
                             }
                             return StepResult::done();
                         })
                .take());
    }

    // 4. Render's form rows clipped when the panels were narrow (the window small, or the dock splitters pulled in).
    out.push_back(
        T("regress.render-narrow-rows", "regress", "Render's settings rows fit when the panel is pulled narrow")
            .screen("Render > Settings")
            .component("Render settings form rows")
            .expect("with the splitter between Settings and the panel beside it dragged 220 pt left, nothing in "
                    "Render's Settings is cut off at the panel's right edge")
            .tag("regress")
            .tag("layout")
            .step("project", needProject, 20.0)
            .step("go to Render", [](Driver& d) { return goToWorkspace(d, "Render", "render"); })
            .frames("settle", 10)
            .step("drag the splitter left", [](Driver& d) { return dragDockRightEdge(d, "###render.settings", -220.0f); })
            .frames("relayout", 20)
            .check("the panel is narrower", [](Driver& d) -> std::optional<std::string> {
                std::string why;
                const ImGuiDockNode* node = panelDockNode("###render.settings", nullptr, &why);
                if (node == nullptr) {
                    return "Render > Settings is not docked: " + why;
                }
                if (node->Size.x < static_cast<float>(d.num("_dragW0")) - 100.0f) {
                    return std::nullopt;
                }
                return fmt::format("the splitter drag did not narrow Settings ({:.0f} pt, was {:.0f})", node->Size.x,
                                   d.num("_dragW0"));
            })
            .capture("regress-render-narrow")
            .check("no row is cut off", [](Driver& d) -> std::optional<std::string> {
                const auto cut = d.clipped("###render.settings");
                if (cut.empty()) {
                    return std::nullopt;
                }
                std::string list;
                for (std::size_t i = 0; i < cut.size() && i < 6; ++i) {
                    list += (i ? ", " : "") + fmt::format("\"{}\"", cut[i].label);
                }
                return fmt::format("{} control(s) in Render > Settings run past the panel's edge: {}", cut.size(), list);
            })
            .cleanup("View > Reset This Workspace",
                     [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
            .cleanup("relayout", [](Driver& d) { return d.wait(20); })
            .take());

    // Found by this suite: a window made larger and then smaller again drew one frame laid out for the larger window
    // into the smaller swapchain image. The UI pass's scissors fell outside the image, the command buffer was invalid,
    // and the GPU errors it raised were charged to the next Render job's start, which then refused to run.
    out.push_back(T("regress.resize-larger-and-back", "regress", "Growing the window and shrinking it back raises no GPU error")
                      .screen("Overview")
                      .component("window, UI pass")
                      .expect("1920x1080 and back to the starting size: no GPU validation error is logged")
                      .tag("regress")
                      .tag("layout")
                      .step("project", needProject, 20.0)
                      .step("1920x1080", [](Driver& d) { return d.resizeWindow(1920, 1080); })
                      .frames("draw at the large size", 10)
                      .step("1440x900", [](Driver& d) { return d.resizeWindow(1440, 900); })
                      .frames("draw at the smaller size", 10)
                      .step("1920x1080 again", [](Driver& d) { return d.resizeWindow(1920, 1080); })
                      .step("1600x1000", [](Driver& d) { return d.resizeWindow(1600, 1000); })
                      .frames("draw", 10)
                      .check("no GPU error", noErrorsLogged)
                      .take());

    // 3. Inspect > Assets showed none of the project's own files: the project's own files were looked for in the first 200 of
    //    every visible asset (about 2,000).
    out.push_back(
        T("regress.inspect-assets-this-project", "regress", "Inspect > Assets lists the project's own files")
            .screen("Inspect > Assets")
            .component("asset list, scope")
            .expect("the fixture's assets/models/e2e-grass.glb is listed")
            .tag("smoke")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("show the Assets panel",
                  [](Driver& d) {
                      if (d.present(in("###inspect.assets", "Refresh"))) {
                          return StepResult::done();
                      }
                      return clickDockTab(d, "Assets", "###inspect.assets");
                  })
            .step("the project's model is listed",
                  [](Driver& d) {
                      if (d.present(in("###inspect.assets", "e2e-grass"))) {
                          return StepResult::done();
                      }
                      if (d.phase() < 600) { // the list is fetched off the frame; give it 10 s
                          d.setPhase(d.phase() + 1);
                          return StepResult::running("waiting for e2e-grass in the Assets tab");
                      }
                      return StepResult::fail("the Assets tab lists nothing named e2e-grass after 10 s "
                                              "(the fixture has assets/models/e2e-grass.glb)");
                  },
                  20.0)
            .capture("regress-inspect-assets")
            .take());

    // 2. Opening a project anywhere but Desktop or Downloads failed with PERMISSION_DENIED. Runs last in the Home
    //    process: when it passes, the project is closed again.
    out.push_back(
        T("regress.open-outside-desktop", "regress", "Open... opens a project that is outside Desktop and Downloads")
            .home()
            .screen("Home > Open...")
            .component("project open, file grants")
            .expect("choosing a project file in another folder opens it, with no Problem sheet")
            .tag("smoke")
            .tag("regress")
            .tag("last")
            .step("Home, and a project elsewhere",
                  [](Driver& d) {
                      if (d.projectOpen()) {
                          return StepResult::skip("needs Home (run without --project)");
                      }
                      const char* repo = std::getenv("AVGEN_E2E_REPO");
                      if (repo == nullptr || *repo == 0) {
                          return StepResult::skip("AVGEN_E2E_REPO is not set (tools/studio-e2e/run.sh sets it)");
                      }
                      namespace fs = std::filesystem;
                      const fs::path from = fs::path(repo) / "examples" / "audio-response-lab";
                      const fs::path to = d.scratch() / "Shows" / "Elsewhere";
                      std::error_code ec;
                      fs::create_directories(to, ec);
                      for (const char* f : {"audio-response-lab.json", "audio-response-lab.scene.json"}) {
                          fs::copy_file(from / f, to / f, fs::copy_options::overwrite_existing, ec);
                          if (ec) {
                              return StepResult::fail(fmt::format("could not copy the fixture: {}", ec.message()));
                          }
                      }
                      d.vars["file"] = (to / "audio-response-lab.json").string();
                      d.answerNextDialog(d.vars["file"]);
                      return StepResult::done();
                  })
            .click("Open...", exactly(kHome, "Open..."))
            .step("the project opens",
                  [](Driver& d) {
                      if (d.windowOpen("Problem##studio-failure")) {
                          return StepResult::fail("a Problem sheet came up instead of the project");
                      }
                      if (d.projectOpen()) {
                          return StepResult::done(d.projectFile().string());
                      }
                      return StepResult::running("waiting for the project to open");
                  },
                  30.0)
            .capture("regress-open-outside")
            .step("close it (Home again for what follows)", [](Driver& d) { return openMenuItem(d, "File", "Close Project"); })
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .take());

    // Create's Attach button and a file dropped on the window: a model joins the project's assets, anything else is copied
    // into references/, the chips show and can be removed, and the orchestrator is told the project-relative paths.
    out.push_back(
        T("regress.create-attach", "regress", "Create's Attach button and a dropped file hand files to the orchestrator")
            .screen("Create > composer")
            .component("Attach button, attachment chips, Send")
            .expect("Attach copies files into the project (a model into assets/models, the rest into references/) and shows a chip "
                    "each; a dropped file does the same; the chip's x removes it; Send tells the orchestrator the paths")
            .tag("regress")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("files to attach, and the dialog's answer",
                  [](Driver& d) {
                      const char* home = std::getenv("HOME"); // the scratch Desktop: a folder the session may read
                      const std::filesystem::path dir = std::filesystem::path(home != nullptr ? home : "/nonexistent") / "Desktop" / "attach-fixture";
                      writeFile(dir / "mood board.png", std::string("\x89PNG\r\n\x1a\n", 8) + "tiny");
                      writeFile(dir / "notes.txt", "a note");
                      writeFile(dir / "ship.glb", tinyGlb());
                      writeFile(dir / "dropped.pdf", "%PDF-1.4 tiny");
                      d.answerNextDialog((dir / "mood board.png").string() + "\n" + (dir / "notes.txt").string() + "\n" +
                                         (dir / "ship.glb").string());
                      return StepResult::done();
                  })
            .click("Attach", exactly(kThreadWindow, "Attach"))
            .waitFor("three chips, the model imported",
                     [](Driver& d) {
                         const auto got = d.create()->attachments();
                         return got.size() == 3 && std::none_of(got.begin(), got.end(), [](const std::string& g) { return g.empty(); });
                     },
                     "the files to be attached", 30.0)
            .check("the files landed in the project",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::filesystem::path root = d.projectFile().parent_path();
                       const auto got = d.create()->attachments();
                       for (const char* want : {"references/mood board.png", "references/notes.txt", "assets/models/ship.glb"}) {
                           if (std::find(got.begin(), got.end(), want) == got.end() || !std::filesystem::is_regular_file(root / want)) {
                               return fmt::format("{} was not attached and copied into the project", want);
                           }
                       }
                       if (std::filesystem::is_symlink(root / "references/notes.txt")) {
                           return std::string("a reference is a link, not a copy");
                       }
                       return std::nullopt;
                   })
            .step("a file dropped on the window",
                  [](Driver& d) { return d.dropFile(std::filesystem::path(std::getenv("HOME")) / "Desktop" / "attach-fixture" / "dropped.pdf"); })
            .waitFor("the dropped file is a fourth chip", [](Driver& d) { return d.create()->attachments().size() == 4; },
                     "the drop to be attached", 10.0)
            .check("the dropped file is in references/",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!std::filesystem::is_regular_file(d.projectFile().parent_path() / "references" / "dropped.pdf")) {
                           return std::string("references/dropped.pdf is not there");
                       }
                       return std::nullopt;
                   })
            .click("the dropped chip's x", withIndex(exactly(kThreadWindow, ui::kit::icon::kClose), 3))
            .waitFor("the chip is gone", [](Driver& d) { return d.create()->attachments().size() == 3; }, "the x to remove it", 5.0)
            .check("removing the chip removed its copy",
                   [](Driver& d) -> std::optional<std::string> {
                       if (std::filesystem::exists(d.projectFile().parent_path() / "references" / "dropped.pdf")) {
                           return std::string("references/dropped.pdf is still there after its chip was removed");
                       }
                       return std::nullopt;
                   })
            .type("a message", byId(kThreadWindow, "##message"), "Use these for the mood")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("the orchestrator got the paths",
                     [](Driver& d) {
                         const std::string log = fakeClaudeLog(d);
                         return log.find("Attached: references/mood board.png, references/notes.txt, assets/models/ship.glb") !=
                                std::string::npos;
                     },
                     "the orchestrator to receive the message", 30.0)
            .check("the thread shows the message with its attachments and the chips are cleared",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!d.create()->attachments().empty()) {
                           return std::string("the chips stayed after Send");
                       }
                       for (const auto& m : d.create()->model().log().messages()) {
                           if (m.role == "person" && m.text.find("Attached: references/mood board.png") != std::string::npos) {
                               return std::nullopt;
                           }
                       }
                       return std::string("no person message in the thread carries the attachments");
                   })
            .take());

    // ADR-3296: a filmed take attached in Create. The orchestrator is told how long it is, its size and its rate.
    out.push_back(
        T("regress.create-attach-video", "regress", "A video attached in Create is copied, and its length, size and rate are told")
            .screen("Create > composer")
            .component("Attach button, attachment chips, Send")
            .expect("Attach copies a video into references/ without holding up the window, and Send names it with its length, "
                    "size and rate; a file that is no video says so")
            .tag("regress")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a video, a broken one, and the dialog's answer",
                  [](Driver& d) {
                      const std::filesystem::path dir = std::filesystem::path(std::getenv("HOME")) / "Desktop" / "attach-video";
                      std::error_code ec;
                      std::filesystem::create_directories(dir, ec);
                      std::filesystem::remove(dir / "take.mov", ec);
                      assets::VideoSettings s;
                      s.width = 180;
                      s.height = 320;
                      s.fps = 30.0;
                      s.backend = "native";
                      auto w = assets::openVideoWriter(dir / "take.mov", s);
                      if (!w) {
                          return StepResult::fail("the test's video could not be made: " + w.error().message);
                      }
                      const std::vector<std::uint8_t> grey(std::size_t{180} * 320 * 4, 120);
                      for (int k = 0; k < 60; ++k) {
                          (void)(*w)->writeFrame(grey);
                      }
                      (void)(*w)->finish();
                      writeFile(dir / "broken.mov", "not a video");
                      d.answerNextDialog((dir / "take.mov").string() + "\n" + (dir / "broken.mov").string());
                      return StepResult::done();
                  })
            .click("Attach", exactly(kThreadWindow, "Attach"))
            .waitFor("two chips, copied",
                     [](Driver& d) {
                         const auto got = d.create()->attachments();
                         return got.size() == 2 && std::none_of(got.begin(), got.end(), [](const std::string& g) { return g.empty(); });
                     },
                     "the videos to be attached", 30.0)
            .type("a message", byId(kThreadWindow, "##message"), "At the start I wave")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("the orchestrator got the length, the size and the rate",
                     [](Driver& d) {
                         const std::string log = fakeClaudeLog(d);
                         return log.find("references/take.mov (a video, 0:02.0 long, 180 x 320, 30 pictures a second)") != std::string::npos &&
                                log.find("references/broken.mov (a video this Mac cannot read:") != std::string::npos;
                     },
                     "the orchestrator to receive the message", 30.0)
            .take());

    // Settings > Claude > Agents offered only Opus, Sonnet and Haiku (kAgentModels predates Fable). Choose Fable on all
    // three rows with the pointer; it must be saved and reach `claude --model` and the agents file the fake Claude gets.
    {
        T t("regress.settings-fable-model", "regress", "Settings > Claude > Agents offers Fable on every row, and it reaches claude");
        t.screen("Settings > Claude > Agents")
            .component("model combos")
            .expect("each of the Orchestrator, Engine agent and Art agent rows lists Fable; choosing it is saved in the "
                    "settings (orchestrator, engine and art) and the next message gives the engine and art agents fable in the agents file")
            .tag("regress")
            .tag("real-input")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .step("scroll to the Agents table",
                  [](Driver& d) { return scrollToAgents(d, 2); },
                  15.0)
            .frames("settled", 4);
        for (int row = 0; row < 3; ++row) {
            t.step("model combo " + std::to_string(row), [row](Driver& d) {
                const auto [x, y] = modelComboAt(d, row);
                return x < 0.0f ? StepResult::fail("the Model column's combo is not on screen") : d.clickAt(x, y);
            })
                .frames("the list opens", 3)
                .check("Fable is listed",
                       [](Driver& d) -> std::optional<std::string> {
                           return d.present(in("##Combo_", "Fable")) ? std::nullopt
                                                                      : std::optional<std::string>("the model list has no Fable");
                       })
                .click("Fable", exactly("##Combo_", "Fable"))
                .frames("applies", 4);
        }
        t.step("Settings is saved",
               [](Driver& d) {
                   const char* dir = std::getenv("AVGEN_PREFS_DIR");
                   std::ifstream in(std::filesystem::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
                   const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
                   if (doc.is_discarded()) {
                       return d.phase() < 300 ? (d.setPhase(d.phase() + 1), StepResult::running("waiting for settings.json"))
                                              : StepResult::fail("no readable settings.json in the preferences folder");
                   }
                   const auto& c = doc.value("claude", nlohmann::json::object());
                   const auto& a = c.value("agents", nlohmann::json::object());
                   const bool all = c.value("model", "") == "fable" && a.value("engine", nlohmann::json::object()).value("model", "") == "fable" &&
                                    a.value("art", nlohmann::json::object()).value("model", "") == "fable";
                   if (all) {
                       return StepResult::done();
                   }
                   return d.phase() < 300 ? (d.setPhase(d.phase() + 1), StepResult::running("waiting for fable in settings.json"))
                                          : StepResult::fail("settings.json does not hold fable for the orchestrator, engine and art rows: " + doc.dump());
               },
               15.0)
            .key("close Settings", "Escape")
            .frames("closed", 4)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThreadWindow, "##message"), "hello fable")
            .click("Send", exactly(kThreadWindow, "Send"))
            .waitFor("claude was started",
                     [](Driver& d) { return fakeClaudeLog(d).find("hello fable") != std::string::npos; },
                     "the orchestrator to receive the message", 30.0)
            .check("fable in the agents file", [](Driver& d) -> std::optional<std::string> {
                // The orchestrator's own `--model` is not reachable here: an --ai-script run keeps its stand-in's setup.
                std::istringstream lines(fakeClaudeLog(d));
                std::string line;
                while (std::getline(lines, line)) {
                    const nlohmann::json r = nlohmann::json::parse(line, nullptr, false);
                    if (!r.is_discarded() && r.value("event", "") == "agents" && r.contains("definitions")) {
                        const auto& defs = r["definitions"];
                        if (defs.contains("engine") && defs["engine"].value("model", "") == "fable" && defs.contains("art") &&
                            defs["art"].value("model", "") == "fable") {
                            return std::nullopt;
                        }
                    }
                }
                return std::string("the agents file does not give the engine and art agents the model fable");
            });
        out.push_back(t.take());
    }

    // 124 (project loading): opening Neon Dreams landed in Overview, which shows no picture, and the editor drew the
    // world at the window's full size anyway; those frames hung the GPU (ADR-3063).
    {
        auto drawnAt = std::make_shared<std::uint64_t>(0);
        out.push_back(
            T("regress.overview-draws-no-world", "regress", "Overview does not draw the world; Inspect draws it again")
                .screen("Overview, Inspect")
                .component("the viewport policy")
                .expect("in Overview (no canvas) the world is not drawn; switching to Inspect through the switcher draws it "
                        "on the next frames")
                .tag("regress")
                .step("needs a project", needProject)
                .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
                .frames("let it settle", 10)
                .step("note the frames drawn", [drawnAt](Driver& d) {
                    *drawnAt = d.worldFramesDrawn();
                    return StepResult::done();
                })
                .frames("ten frames in Overview", 10)
                .check("Overview drew no world", [drawnAt](Driver& d) -> std::optional<std::string> {
                    if (!d.worldUnwatched()) {
                        return std::string("the editor does not report the world as unwatched in Overview");
                    }
                    if (d.worldFramesDrawn() != *drawnAt) {
                        return fmt::format("{} world frame(s) drawn in Overview", d.worldFramesDrawn() - *drawnAt);
                    }
                    return std::nullopt;
                })
                .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                .frames("a few frames", 6)
                .check("Inspect draws the world", [drawnAt](Driver& d) -> std::optional<std::string> {
                    if (d.worldUnwatched()) {
                        return std::string("the world is still reported unwatched in Inspect");
                    }
                    if (d.worldFramesDrawn() <= *drawnAt) {
                        return std::string("no world frame drawn after switching to Inspect");
                    }
                    return std::nullopt;
                })
                .check("no error logged", noErrorsLogged)
                .take());
    }

    // An agent's scene edit shows in the viewport while a render job (the review set, an agent's render) runs: the
    // viewport was suspended for ANY job in the host's loop, so a model placed meanwhile was not drawn or uploaded
    // until the last render ended (ADR-364 suspends for the operator's own render only).
    {
        auto atNode = std::make_shared<std::uint64_t>(0);
        auto startedAt = std::make_shared<std::chrono::steady_clock::time_point>();
        auto jobAtNode = std::make_shared<bool>(false);
        auto openBefore = std::make_shared<std::size_t>(0);
        T t("regress.agent-model-shows-during-render", "regress",
            "A model an agent places while renders run is drawn by the viewport at a reduced rate");
        t.screen("Create, Inspect")
            .component("the viewport policy, the agent's scene edits")
            .expect("while the host renders a long 4K sequence for Claude, the engine agent adds a textured model; the node "
                    "is in the scene at once and, before the renders end, the viewport draws the world at the reduced "
                    "cadence (not zero frames, not every frame): it is not suspended for a render the operator did not start")
            .tag("regress")
            .tag("real-input")
            .tag("ai")
            .step("needs a project", needProject)
            .step("a textured model in the project", [](Driver& d) {
                const std::string err = writeTexturedGlb(d.projectFile().parent_path() / "assets" / "models" / "isync-tree.glb");
                return err.empty() ? StepResult::done() : StepResult::fail(err);
            });
        chatSend(t, "Place the textured tree while renders run")
            .step("watch it in Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .waitFor("the node is in the scene", [](Driver& d) { return d.sceneHasNode("isync_tree"); },
                     "the engine agent's scene.create_node", 60.0)
            .step("note the moment", [atNode, startedAt, jobAtNode](Driver& d) {
                *atNode = d.worldFramesDrawn();
                *startedAt = std::chrono::steady_clock::now();
                *jobAtNode = d.renderJobInLoop();
                return StepResult::done();
            })
            .waitFor("two seconds pass or the renders end",
                     [startedAt](Driver& d) {
                         return !d.renderJobInLoop() ||
                                std::chrono::steady_clock::now() - *startedAt > std::chrono::seconds(2);
                     },
                     "two seconds", 30.0)
            .check("the renders were still running (the test's set-up)", [jobAtNode](Driver& d) -> std::optional<std::string> {
                if (!*jobAtNode || !d.renderJobInLoop()) {
                    return std::string("no render job was in the loop when the model appeared and two seconds later: "
                                       "the renders are too short for this test");
                }
                return std::nullopt;
            })
            .check("the viewport drew the world meanwhile, at the reduced rate",
                   [atNode, startedAt](Driver& d) -> std::optional<std::string> {
                       const std::uint64_t drawn = d.worldFramesDrawn() - *atNode;
                       const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - *startedAt).count();
                       // 8 fps is about 16 frames in 2 s; allow a slow frame or two. It must also be well under the UI's
                       // own rate (it is a reduction, not a full-rate draw).
                       if (d.worldSuspended() || drawn < 6) {
                           return fmt::format("{} world frame(s) drawn in {:.1f} s after the model appeared while a render ran "
                                              "(suspended: {})",
                                              drawn, seconds, d.worldSuspended());
                       }
                       if (static_cast<double>(drawn) > seconds * 14.0) {
                           return fmt::format("{} world frames in {:.1f} s: not the reduced rate", drawn, seconds);
                       }
                       return std::nullopt;
                   })
            // The delegation card now in Create's thread: its Details button and its head are two targets; a click on
            // each does its own thing.
            .step("back to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("note whether the card is open", [openBefore](Driver& d) {
                if (d.create() == nullptr) {
                    return StepResult::fail("no Create workspace");
                }
                *openBefore = d.create()->openDelegationCount();
                return StepResult::done();
            })
            .step("click the card's head", [](Driver& d) {
                const auto all = d.items().findAll(Query{"", "Details", true, false, 0, true});
                if (all.empty()) {
                    return StepResult::fail("no Details button on the delegation card");
                }
                const Item* card = *std::max_element(all.begin(), all.end(), [](const Item* a, const Item* b) {
                    return a->rect.y0 < b->rect.y0;
                });
                // Left of the button, on the head row: the card's own click area.
                return d.clickAt(card->rect.x0 - 120.0f, card->rect.y0 - 10.0f);
            })
            .frames("a few frames", 4)
            .check("the click folded or unfolded the card, not Details", [openBefore](Driver& d) -> std::optional<std::string> {
                if (d.create()->openDelegationCount() == *openBefore) {
                    return std::string("a click on the delegation card's head did not fold or unfold it");
                }
                if (d.create()->detailsOpen()) {
                    return std::string("a click on the card's head opened Details");
                }
                return std::nullopt;
            })
            .step("click Details", [](Driver& d) {
                const auto all = d.items().findAll(Query{"", "Details", true, false, 0, true});
                if (all.empty()) {
                    return StepResult::fail("no Details button on the delegation card");
                }
                const Item* card = *std::max_element(all.begin(), all.end(), [](const Item* a, const Item* b) {
                    return a->rect.y0 < b->rect.y0;
                });
                return d.clickAt(card->centre().x, card->centre().y);
            })
            .frames("a few frames", 4)
            .check("Details opened and the card stayed as it was", [openBefore](Driver& d) -> std::optional<std::string> {
                if (!d.create()->detailsOpen()) {
                    return std::string("a click on the card's Details button did not open Details");
                }
                const std::size_t afterHead = d.create()->openDelegationCount();
                if (afterHead == *openBefore) {
                    return std::string("a click on Details undid the head click");
                }
                return std::nullopt;
            })
            .step("close Details", [](Driver& d) {
                d.create()->closeDetails();
                return StepResult::done();
            })
            .check("no error logged", noErrorsLogged)
            // The 4K sequence outlives the test now that the window keeps running beside it: cancel it, and let the host's
            // loop empty (the review set that followed the request finishes), so the next test's renders have the queue.
            .cleanup("cancel the long sequence",
                     [](Driver& d) {
                         std::string err;
                         const nlohmann::json list = d.callAssistantTool("job.list", {{"limit", 50}}, &err);
                         for (const auto& j : list.value("jobs", nlohmann::json::array())) {
                             const std::string state = j.value("state", "");
                             if (state == "queued" || state == "preparing" || state == "running") {
                                 (void)d.callAssistantTool("job.cancel", {{"id", j.value("id", "")}}, &err);
                             }
                         }
                         return StepResult::done();
                     })
            .cleanup("the renders end", [](Driver& d) {
                return d.renderJobInLoop() ? StepResult::running("renders in the host's loop") : StepResult::done();
            }, 120.0);
        out.push_back(t.take());
    }

    // The owner's report: "the orchestrator just captured a few frames and every time it was rendering the whole app froze
    // up til it was done". An agent's capture is a job nobody at the editor started; the window keeps answering input and
    // drawing its panels while it renders (the viewport at its reduced rate), and the stills come out right.
    {
        struct Watch {
            using Clock = std::chrono::steady_clock;
            bool on = false;
            bool clicked = false;
            bool sawJob = false;
            Clock::time_point began, last, queuedAt;
            std::vector<double> intervals; // ms between consecutive frames from Send until the captures were done
            std::string typed;             // what the message box must end with
            bool typing = false;
            int frame = 0, queuedFrame = 0, letters = 0, seen = 0;
            double worstLatencyMs = 0.0;
            int worstLatencyFrames = 0;
            double load = 0.0; // the machine's 1-minute load average when the captures began
        };
        auto w = std::make_shared<Watch>();
        // The window's own budgets. A frame of 100 ms is about three missed frames of a 30 Hz panel: visible, but no
        // freeze; it is well above the worst frames this machine draws under heavy build load with no render at all, and
        // far below the seconds-long frames of a frozen window.
        constexpr double kWorstFrameMs = 100.0;
        constexpr double kWorstLatencyMs = 150.0; // a typed letter is in the box within this much wall time
        constexpr int kWorstLatencyFrames = 4;    // ... and within this many frames
        T t("regress.capture-keeps-ui-responsive", "regress",
            "An agent's frame captures do not freeze the window: typing and panels stay interactive while they render");
        t.screen("Create")
            .component("the render job host, the frame loop")
            .expect("while the orchestrator captures two 1920x1080 offline stills (one played from 0, one sought), the person "
                    "types into the message box: every letter is in the box within a few frames, no UI frame takes more "
                    "than 100 ms, and both stills succeed at the project's size")
            .tag("regress")
            .tag("real-input")
            .tag("ai")
            .step("needs a project", needProject)
            .step("no render in the host's loop (an earlier test's)", [](Driver& d) {
                return d.renderJobInLoop() ? StepResult::running("renders in the host's loop") : StepResult::done();
            }, 120.0)
            // Set-up, not measured: one capture first, so the offline tier's pipelines are compiled (the scratch HOME's
            // pipeline cache starts cold; a person's is warm after their first render with a build).
            .step("an offline capture first, waited for (compiles the offline pipelines)",
                  [](Driver& d) {
                      std::string err;
                      const nlohmann::json r = d.callAssistantTool(
                          "render.capture", {{"time", 0.5}, {"tier", "offline"}, {"path", "renders/e2e-responsive-warm.png"}},
                          &err);
                      if (!err.empty() || !r.contains("job")) {
                          return StepResult::fail("render.capture: " + err + " " + r.dump().substr(0, 300));
                      }
                      const nlohmann::json w2 =
                          d.callAssistantTool("job.wait", {{"id", r["job"]}, {"timeoutMs", 300000}}, &err);
                      if (!err.empty() || w2.value("state", "") != "succeeded") {
                          return StepResult::fail("job.wait: " + err + " " + w2.dump().substr(0, 300));
                      }
                      return StepResult::done();
                  },
                  320.0);
        chatSend(t, "Capture two review stills while I keep typing")
            .step("type a letter every quarter second while the captures render; time every frame",
                  [w](Driver& d) -> StepResult {
                      const auto now = Watch::Clock::now();
                      const auto ms = [](Watch::Clock::duration dt) {
                          return std::chrono::duration<double, std::milli>(dt).count();
                      };
                      ++w->frame;
                      if (!w->on) {
                          w->on = true;
                          w->began = w->last = w->queuedAt = now;
                          double avg[3] = {0.0, 0.0, 0.0};
                          if (getloadavg(avg, 3) > 0) {
                              w->load = avg[0];
                          }
                      } else {
                          w->intervals.push_back(ms(now - w->last));
                          w->last = now;
                      }
                      w->sawJob = w->sawJob || d.renderJobInLoop();
                      if (!w->clicked) {
                          const StepResult r = d.click(byId(kThreadWindow, "##message"));
                          if (r.state == StepState::Failed) {
                              return r;
                          }
                          w->clicked = r.state == StepState::Done;
                          if (!w->clicked) {
                              return StepResult::running("clicking into the message box");
                          }
                      }
                      auto* c = d.create();
                      if (c == nullptr) {
                          return StepResult::fail("no Create workspace");
                      }
                      const std::string draft = c->draft();
                      const bool pending = w->seen < w->letters;
                      if (pending && draft.size() >= w->typed.size() &&
                          draft.compare(draft.size() - w->typed.size(), w->typed.size(), w->typed) == 0) {
                          w->seen = w->letters;
                          w->worstLatencyMs = std::max(w->worstLatencyMs, ms(now - w->queuedAt));
                          w->worstLatencyFrames = std::max(w->worstLatencyFrames, w->frame - w->queuedFrame);
                      } else if (pending && ms(now - w->queuedAt) > 10'000.0) {
                          return StepResult::fail(fmt::format("a letter typed 10 s ago is not in the message box (it holds "
                                                              "'{}', expected it to end with '{}')",
                                                              draft, w->typed));
                      }
                      if (w->typing) {
                          const StepResult r = d.typeText(std::string(1, w->typed.back()));
                          if (r.state == StepState::Failed) {
                              return r;
                          }
                          w->typing = r.state == StepState::Running;
                      } else if (w->seen == w->letters && ms(now - w->queuedAt) >= 250.0) {
                          static constexpr std::string_view kWords = "keep typing while it renders ";
                          w->typed.push_back(kWords[static_cast<std::size_t>(w->letters) % kWords.size()]);
                          ++w->letters;
                          w->queuedAt = now;
                          w->queuedFrame = w->frame;
                          d.setPhase(0); // a fresh gesture for this letter
                          const StepResult r = d.typeText(std::string(1, w->typed.back()));
                          if (r.state == StepState::Failed) {
                              return r;
                          }
                          w->typing = r.state == StepState::Running;
                      }
                      // Done when both captures have been through the host's loop and it is empty again.
                      if (w->sawJob && !d.renderJobInLoop() && !w->typing && w->seen == w->letters) {
                          return StepResult::done(fmt::format("{} frame(s) over {:.1f} s, {} letter(s) typed",
                                                              w->intervals.size(), ms(now - w->began) / 1000.0,
                                                              w->letters));
                      }
                      return StepResult::running(w->sawJob ? "the captures are rendering" : "waiting for the captures");
                  },
                  600.0)
            .waitFor("the request ends", [](Driver& d) { return !taskRunning(d); }, "the orchestrator's job.wait calls", 120.0)
            .check("the window stayed interactive while the captures rendered",
                   [w](Driver& d) -> std::optional<std::string> {
                       if (w->intervals.size() < 10 || w->letters < 4) {
                           return fmt::format("the captures were too short to measure ({} frame(s), {} letter(s))",
                                              w->intervals.size(), w->letters);
                       }
                       std::vector<double> sorted = w->intervals;
                       std::sort(sorted.begin(), sorted.end());
                       const double worst = sorted.back();
                       const double p95 = sorted[sorted.size() * 95 / 100];
                       double sum = 0.0;
                       for (const double v : sorted) {
                           sum += v;
                       }
                       const std::size_t over50 = static_cast<std::size_t>(
                           std::count_if(sorted.begin(), sorted.end(), [](double v) { return v > 50.0; }));
                       const std::string facts = fmt::format(
                           "{} frame(s) in {:.1f} s while the captures rendered: mean {:.1f} ms, p95 {:.1f} ms, worst {:.1f} "
                           "ms, {} over 50 ms; {} letter(s) typed, the slowest in the box after {:.1f} ms ({} frame(s)); "
                           "load average {:.1f}",
                           sorted.size(), sum / 1000.0, sum / static_cast<double>(sorted.size()), p95, worst, over50,
                           w->letters, w->worstLatencyMs, w->worstLatencyFrames, w->load);
                       d.note(facts);
                       d.timing("UI frame while an agent's captures render", sum / static_cast<double>(sorted.size()),
                                static_cast<int>(sorted.size()), kWorstFrameMs, worst);
                       if (worst > kWorstFrameMs || w->worstLatencyMs > kWorstLatencyMs ||
                           w->worstLatencyFrames > kWorstLatencyFrames) {
                           return "the window was not interactive: " + facts;
                       }
                       return std::nullopt;
                   })
            .check("both stills succeeded at the project's size", [](Driver& d) -> std::optional<std::string> {
                std::string err;
                const nlohmann::json list = d.callAssistantTool("job.list", {{"detail", true}, {"limit", 50}}, &err);
                if (!err.empty()) {
                    return "job.list: " + err;
                }
                int found = 0;
                for (const auto& j : list.value("jobs", nlohmann::json::array())) {
                    const std::string path = j.value("request", nlohmann::json::object()).value("path", std::string{});
                    if (j.value("tool", "") != "render.capture" || (path.find("e2e-responsive-play") == std::string::npos &&
                                                                    path.find("e2e-responsive-seek") == std::string::npos)) {
                        continue;
                    }
                    ++found;
                    if (j.value("state", "") != "succeeded") {
                        return fmt::format("{} {}: {}", path, j.value("state", ""), j.dump().substr(0, 600));
                    }
                    const auto image = assets::loadImage(path, false);
                    if (!image || image->width != 1920 || image->height != 1080) {
                        return fmt::format("{} is not a 1920x1080 image", path);
                    }
                }
                return found == 2 ? std::nullopt : std::optional<std::string>(fmt::format("{} capture job(s), not 2", found));
            })
            .check("no error logged", noErrorsLogged)
            // The draft cleared as a person would, and the box let go, so the next test's keys reach what it points at.
            .cleanup("select the draft", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete it", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the message box", [](Driver&) {
                ImGui::ClearActiveID();
                ImGui::SetWindowFocus(nullptr);
                return StepResult::done();
            });
        out.push_back(t.take());
    }

    // A plain left drag pans the result viewer (in every mode and on clips); Cmd marks a note; a Space tap flips or plays
    // and never starts the project.
    // ADR-3373. Space never starts or stops the project in Create, whatever has the keyboard or the pointer.
    {
        const auto notPlaying = [](const char* where) {
            return [where](Driver& d) -> std::optional<std::string> {
                return d.engine()->isPlaying() ? std::optional<std::string>(fmt::format("Space {} played the project", where))
                                               : std::nullopt;
            };
        };
        const auto canvasPoint = [](Driver& d, float u, float v) {
            const auto& panes = d.create()->viewer().panes();
            const auto r = panes.empty() ? ui::workspace::ViewRect{} : panes.front().image;
            return std::array<float, 2>{r.x + r.w * u, r.y + r.h * v};
        };
        T t("regress.create-space-never-plays", "regress", "Space in Create never starts or stops the project");
        t.screen("Create")
            .component("transport keys")
            .expect("with nothing focused, with a result card clicked, over a still and after a note is placed, Space leaves "
                    "the project stopped; in Advanced it plays")
            .tag("regress")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a still",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("render.capture", {{"path", "renders/e2e-space.png"}, {"time", 1.0}, {"history", "seek"},
                                                          {"width", 480}, {"height", 270}},
                                       &err);
                      d.setPlaying(false);
                      return err.empty() ? StepResult::done() : StepResult::fail("render.capture refused: " + err);
                  },
                  90.0)
            .waitFor("Results lists it",
                     [](Driver& d) { return d.present(byId("###create.results", "##card")); }, "the still in the rail", 120.0)
            .key("nothing focused", "Escape")
            .key("Space, nothing focused", "Space")
            .frames("settle", 8)
            .check("stopped", notPlaying("with nothing focused"))
            .click("click a result card", withIndex(byId("###create.results", "##card"), 0))
            .frames("settle", 8)
            .key("Space, a card focused", "Space")
            .frames("settle", 8)
            .check("stopped", notPlaying("with a result card focused"))
            .step("over the still", [canvasPoint](Driver& d) {
                const auto at = canvasPoint(d, 0.5f, 0.5f);
                return d.moveTo(at[0], at[1]);
            })
            .frames("hovered", 4)
            .key("Space over the still", "Space")
            .frames("settle", 8)
            .check("stopped", notPlaying("over a still"))
            .step("Cmd + click", [canvasPoint](Driver& d) {
                const auto at = canvasPoint(d, 0.4f, 0.5f);
                return d.cmdClickAt(at[0], at[1]);
            })
            .frames("the field opens", 6)
            .step("type the note", [](Driver& d) { return d.typeText("warmer"); })
            .key("Enter adds it", "Enter")
            .frames("the note is added", 8)
            .key("Space after a note", "Space")
            .frames("settle", 8)
            .check("stopped", notPlaying("after a note"))
            .step("go to Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .key("Escape", "Escape")
            .key("Space in Advanced", "Space")
            .frames("settle", 8)
            .check("playing", [](Driver& d) -> std::optional<std::string> {
                return d.engine()->isPlaying() ? std::nullopt : std::optional<std::string>("Space in Advanced did not play");
            })
            .cleanup("stop and clear", [](Driver& d) {
                d.setPlaying(false);
                d.clearNotes();
                return StepResult::done();
            });
        out.push_back(t.take());
    }

    {
        using ui::workspace::ViewMode;
        const auto stageRect = [](Driver& d) -> std::optional<ui::workspace::ViewRect> {
            const auto& panes = d.create()->viewer().panes();
            if (panes.empty() || !panes.front().ready) {
                return std::nullopt;
            }
            return panes.front().pane;
        };
        // The viewer's picks: two stills, then the clip.
        const auto pick = [](Driver& d, bool clip, int nth) -> std::string {
            const auto groups = d.create()->results();
            int seen = 0;
            for (const auto& g : groups) {
                for (const auto& c : g.cards) {
                    const bool isClip = !c.video.empty();
                    // Only this test's own renders: other tests leave results in the same project.
                    const bool mine = (isClip ? c.video : c.image).find("e2e-pan-") != std::string::npos;
                    if (isClip == clip && mine && c.present && seen++ == nth) {
                        return c.job;
                    }
                }
            }
            return {};
        };
        auto viewBefore = std::make_shared<ui::workspace::ViewTransform>();
        auto wipeBefore = std::make_shared<float>(0.5f);
        auto flipBefore = std::make_shared<bool>(false);
        auto showMode = [](ViewMode m) {
            return [m](Driver& d) {
                d.create()->viewer().state().mode = m;
                return StepResult::done();
            };
        };
        T t("regress.viewer-pan", "regress", "a plain left drag pans Create's result viewer, Cmd + click or drag makes a note, a Space tap is unchanged");
        t.screen("Create > Results viewer")
            .component("result viewer, pan and notes")
            .expect("on a zoomed still a plain left drag moves the view and makes no note; Cmd + click and Cmd + drag make a "
                    "note and leave the view; a plain drag on the wipe divider moves the divider; a Space tap in Flip still "
                    "flips and Cmd + click does not; on a clip a Space tap plays and pauses and Cmd + click does not")
            .tag("regress")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("two stills and a clip (render.capture, render.start into the project)",
                  [](Driver& d) {
                      std::string err;
                      for (const char* name : {"renders/e2e-pan-1.png", "renders/e2e-pan-2.png"}) {
                          (void)d.callTool("render.capture", {{"path", name},
                                                              {"time", std::string(name).find("-2") != std::string::npos ? 2.0 : 1.0},
                                                              {"history", "seek"},
                                                              {"width", 480},
                                                              {"height", 270}},
                                           &err);
                          if (!err.empty()) {
                              return StepResult::fail("render.capture refused: " + err);
                          }
                      }
                      (void)d.callTool("render.start", {{"range", "0:1"},
                                                        {"fps", 12},
                                                        {"width", 256},
                                                        {"height", 144},
                                                        {"output", "video"},
                                                        {"path", "renders/e2e-pan-clip.mp4"},
                                                        {"history", "seek"}},
                                       &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.start refused: " + err);
                      }
                      return StepResult::done();
                  },
                  90.0)
            .waitFor("Results lists all three",
                     [pick](Driver& d) {
                         return d.create() != nullptr && !pick(d, false, 1).empty() && !pick(d, true, 0).empty();
                     },
                     "two stills and a clip in the rail (listed again within 15 s)", 120.0)
            .step("show still 1 alone",
                  [pick](Driver& d) {
                      auto& st = d.create()->viewer().state();
                      st.picked = true;
                      st.a = pick(d, false, 0);
                      st.b = pick(d, false, 1);
                      st.mode = ViewMode::Single;
                      st.view = {};
                      return StepResult::done();
                  })
            .frames("the picture loads", 40)
            .step("zoom in on the picture",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.scroll(r->x + r->w * 0.5f, r->y + r->h * 0.5f, 6.0f) : StepResult::fail("no picture");
                  })
            .frames("settle", 6)
            .step("note the view",
                  [viewBefore](Driver& d) {
                      *viewBefore = d.create()->viewer().state().view;
                      return StepResult::done();
                  })
            .step("a plain left drag",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.drag(r->x + r->w * 0.5f, r->y + r->h * 0.5f, r->x + r->w * 0.5f + 80.0f,
                                        r->y + r->h * 0.5f + 40.0f, 8)
                               : StepResult::fail("no picture");
                  })
            .frames("settle", 6)
            .check("the view moved and no note began", [viewBefore](Driver& d) -> std::optional<std::string> {
                if (d.create()->viewer().state().view == *viewBefore) {
                    return std::string("a plain left drag did not move the view");
                }
                if (d.create()->notes().composing()) {
                    return std::string("a plain left drag began a note");
                }
                return std::nullopt;
            })
            .step("note the view", [viewBefore](Driver& d) {
                *viewBefore = d.create()->viewer().state().view;
                return StepResult::done();
            })
            .step("the project stopped, pointer on the still",
                  [stageRect](Driver& d) {
                      d.setPlaying(false);
                      const auto r = stageRect(d);
                      return r ? d.moveTo(r->x + r->w * 0.5f, r->y + r->h * 0.5f) : StepResult::fail("no picture");
                  })
            .frames("the viewer is hovered", 4)
            .key("Space over a still", "Space")
            .frames("settle", 8)
            .check("the project did not start", [](Driver& d) -> std::optional<std::string> {
                return d.engine()->isPlaying() ? std::optional<std::string>("Space over a still result played the project")
                                               : std::nullopt;
            })
            .step("Cmd + click",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.cmdClickAt(r->x + r->w * 0.4f, r->y + r->h * 0.5f)
                               : StepResult::fail("no picture");
                  })
            .frames("let the field open", 6)
            .check("a note opened and the view stayed", [viewBefore](Driver& d) -> std::optional<std::string> {
                if (!d.create()->notes().composing()) {
                    return std::string("Cmd + click made no note");
                }
                if (d.create()->viewer().state().view != *viewBefore) {
                    return std::string("Cmd + click moved the view");
                }
                return std::nullopt;
            })
            .key("close the note", "Escape")
            .frames("settle", 4)
            .step("Cmd + drag",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.cmdDrag(r->x + r->w * 0.3f, r->y + r->h * 0.3f, r->x + r->w * 0.5f,
                                            r->y + r->h * 0.5f, 8)
                               : StepResult::fail("no picture");
                  })
            .frames("let the field open", 6)
            .check("a box note opened and the view stayed", [viewBefore](Driver& d) -> std::optional<std::string> {
                if (!d.create()->notes().composing()) {
                    return std::string("Cmd + drag made no note");
                }
                if (d.create()->viewer().state().view != *viewBefore) {
                    return std::string("Cmd + drag moved the view");
                }
                return std::nullopt;
            })
            .key("close the note", "Escape")
            .frames("settle", 4)
            .step("wipe mode",
                  [wipeBefore, viewBefore](Driver& d) {
                      auto& st = d.create()->viewer().state();
                      st.mode = ViewMode::Wipe;
                      st.wipe = 0.5f;
                      *wipeBefore = st.wipe;
                      *viewBefore = st.view;
                      return StepResult::done();
                  })
            .frames("settle", 4)
            .step("a plain drag on the divider",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      if (!r) {
                          return StepResult::fail("no picture");
                      }
                      const float x = r->x + r->w; // A's pane ends at the divider (A shows left of it)
                      return d.drag(x, r->y + r->h * 0.5f, x + 60.0f, r->y + r->h * 0.5f, 8);
                  })
            .frames("settle", 6)
            .check("the divider moved and the view stayed", [wipeBefore, viewBefore](Driver& d) -> std::optional<std::string> {
                const auto& st = d.create()->viewer().state();
                if (st.wipe == *wipeBefore) {
                    return std::string("a plain drag on the divider did not move it");
                }
                if (st.view != *viewBefore) {
                    return std::string("a plain drag on the divider panned the picture");
                }
                if (d.create()->notes().composing()) {
                    return std::string("a drag on the divider began a note");
                }
                return std::nullopt;
            })
            .step("flip mode, pointer on the picture",
                  [stageRect, flipBefore](Driver& d) {
                      auto& st = d.create()->viewer().state();
                      st.mode = ViewMode::Flip;
                      st.flipB = false;
                      *flipBefore = false;
                      const auto r = stageRect(d);
                      return r ? d.moveTo(r->x + r->w * 0.5f, r->y + r->h * 0.5f) : StepResult::fail("no picture");
                  })
            .frames("settle", 4)
            .key("Space tap", "Space")
            .frames("settle", 4)
            .check("the tap flipped", [](Driver& d) -> std::optional<std::string> {
                return d.create()->viewer().state().flipB ? std::nullopt
                                                           : std::optional<std::string>("a Space tap in Flip did not flip");
            })
            .step("Cmd + click in flip",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.cmdClickAt(r->x + r->w * 0.5f, r->y + r->h * 0.5f)
                               : StepResult::fail("no picture");
                  })
            .frames("let the field open", 6)
            .check("a note, and no flip", [](Driver& d) -> std::optional<std::string> {
                if (!d.create()->viewer().state().flipB) {
                    return std::string("Cmd + click flipped as well as marking");
                }
                return d.create()->notes().composing() ? std::nullopt
                                                        : std::optional<std::string>("Cmd + click in Flip made no note");
            })
            .key("close the note", "Escape")
            .frames("settle", 4)
            .step("the clip alone",
                  [pick](Driver& d) {
                      auto& st = d.create()->viewer().state();
                      st.a = pick(d, true, 0);
                      st.mode = ViewMode::Single;
                      st.view = {};
                      return StepResult::done();
                  })
            .waitFor("the clip is open",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return c != nullptr && c->frames() > 1 && c->settled();
                     },
                     "the clip opened in the viewer", 40.0)
            .step("pointer on the clip",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.moveTo(r->x + r->w * 0.5f, r->y + r->h * 0.5f) : StepResult::fail("no picture");
                  })
            .frames("settle", 4)
            .key("Space tap plays", "Space")
            .waitFor("playing", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->playing(); },
                     "a Space tap did not start the clip", 10.0)
            .key("Space tap pauses", "Space")
            .waitFor("paused", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && !c->playing(); },
                     "a Space tap did not pause the clip", 10.0)
            .check("the project never started", [](Driver& d) -> std::optional<std::string> {
                return d.engine()->isPlaying() ? std::optional<std::string>("Space over a clip played the project")
                                               : std::nullopt;
            })
            .step("Cmd + click on the clip",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.cmdClickAt(r->x + r->w * 0.5f, r->y + r->h * 0.5f)
                               : StepResult::fail("no picture");
                  })
            .frames("settle", 8)
            .check("a note and no play", [](Driver& d) -> std::optional<std::string> {
                auto* c = d.create()->viewer().clip();
                if (c != nullptr && c->playing()) {
                    return std::string("Cmd + click on a clip toggled play");
                }
                return d.create()->notes().composing() ? std::nullopt
                                                        : std::optional<std::string>("Cmd + click on a clip made no note");
            })
            .key("close the note", "Escape")
            .check("no error logged", noErrorsLogged);
        out.push_back(t.take());
    }

    // The result viewer's right-click menu, and the buttons that no longer do what they did: right-drag and middle-drag
    // pan nothing, the wheel still zooms.
    {
        using ui::workspace::ViewMode;
        const auto stageRect = [](Driver& d) -> std::optional<ui::workspace::ViewRect> {
            const auto& panes = d.create()->viewer().panes();
            if (panes.empty() || !panes.front().ready) {
                return std::nullopt;
            }
            return panes.front().pane;
        };
        const auto menuItem = [](const char* label) { return Query{"", label, true, false, 0, true}; };
        auto viewBefore = std::make_shared<ui::workspace::ViewTransform>();
        auto revealed = std::make_shared<std::filesystem::path>();
        // The first result card that is not the one shown as A: its index among the drawn cards, and its file's name.
        const auto otherCard = [](Driver& d) -> std::optional<std::pair<int, std::string>> {
            int index = 0;
            for (const auto& g : d.create()->results()) {
                for (const auto& c : g.cards) {
                    if (c.job != d.create()->viewer().state().a && c.present && (!c.image.empty() || !c.video.empty())) {
                        return std::pair<int, std::string>{index, std::filesystem::path(c.image.empty() ? c.video : c.image).filename().string()};
                    }
                    ++index;
                }
            }
            return std::nullopt;
        };
        const auto rightClick = [stageRect](Driver& d) {
            const auto r = stageRect(d);
            return r ? d.clickAt(r->x + r->w * 0.4f, r->y + r->h * 0.5f, 1) : StepResult::fail("no picture");
        };
        T t("regress.viewer-context-menu", "regress",
            "right-click on Create's result viewer opens a menu; right-drag and middle-drag pan nothing; the wheel zooms");
        t.screen("Create > Results viewer")
            .component("result viewer, context menu")
            .expect("on a still in the viewer: the wheel zooms; a middle-drag and a right-drag leave the view where it was; a "
                    "right-click opens a menu whose Fit and Actual size set the view, Add note here opens a note field and "
                    "Reveal in Finder asks the host to reveal the picture's file")
            .tag("regress")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("two stills (render.capture into the project: the second is the card the menu is tried on besides)",
                  [](Driver& d) {
                      std::string err;
                      for (const char* name : {"renders/e2e-menu-b.png", "renders/e2e-menu.png"}) {
                          (void)d.callTool("render.capture", {{"path", name},
                                                              {"time", 1.0},
                                                              {"history", "seek"},
                                                              {"width", 480},
                                                              {"height", 270}},
                                           &err);
                          if (!err.empty()) {
                              return StepResult::fail("render.capture refused: " + err);
                          }
                      }
                      return StepResult::done();
                  },
                  60.0)
            .waitFor("the viewer shows it as A",
                     [](Driver& d) { return d.create() != nullptr && !d.create()->viewer().state().a.empty(); },
                     "a result in the viewer", 40.0)
            .waitFor("Results lists it",
                     [](Driver& d) {
                         for (const auto& g : d.create()->results()) {
                             for (const auto& c : g.cards) {
                                 if (c.image.find("e2e-menu") != std::string::npos && c.present) {
                                     return true;
                                 }
                             }
                         }
                         return false;
                     },
                     "the capture in the rail (listed again within 15 s)", 60.0)
            .step("show it alone",
                  [](Driver& d) {
                      auto& st = d.create()->viewer().state();
                      for (const auto& g : d.create()->results()) {
                          for (const auto& c : g.cards) {
                              if (c.image.find("e2e-menu") != std::string::npos && c.present) {
                                  st.a = c.job;
                              }
                          }
                      }
                      st.picked = true;
                      st.b.clear();
                      st.mode = ViewMode::Single;
                      st.view = {};
                      return StepResult::done();
                  })
            .frames("the picture loads", 40)
            .step("wheel over the picture",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.scroll(r->x + r->w * 0.5f, r->y + r->h * 0.5f, 6.0f) : StepResult::fail("no picture");
                  })
            .frames("settle", 6)
            .check("the wheel zoomed", [](Driver& d) -> std::optional<std::string> {
                return d.create()->viewer().state().view.zoom > 1.2f ? std::nullopt
                                                                      : std::optional<std::string>("the wheel did not zoom");
            })
            .step("note the view", [viewBefore](Driver& d) {
                *viewBefore = d.create()->viewer().state().view;
                return StepResult::done();
            })
            .step("middle-drag",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.dragButton(2, r->x + r->w * 0.5f, r->y + r->h * 0.5f, r->x + r->w * 0.5f + 80.0f,
                                              r->y + r->h * 0.5f + 40.0f, 8)
                               : StepResult::fail("no picture");
                  })
            .frames("settle", 6)
            .check("the middle button did nothing", [viewBefore](Driver& d) -> std::optional<std::string> {
                if (d.create()->viewer().state().view != *viewBefore) {
                    return std::string("a middle-drag moved the view");
                }
                if (d.create()->notes().composing() || !d.openPopups().empty()) {
                    return std::string("a middle-drag opened something");
                }
                return std::nullopt;
            })
            .step("right-drag",
                  [stageRect](Driver& d) {
                      const auto r = stageRect(d);
                      return r ? d.dragButton(1, r->x + r->w * 0.5f, r->y + r->h * 0.5f, r->x + r->w * 0.5f + 80.0f,
                                              r->y + r->h * 0.5f + 40.0f, 8)
                               : StepResult::fail("no picture");
                  })
            .frames("settle", 6)
            .check("a right-drag did not pan", [viewBefore](Driver& d) -> std::optional<std::string> {
                return d.create()->viewer().state().view == *viewBefore ? std::nullopt
                                                                         : std::optional<std::string>("a right-drag moved the view");
            })
            .key("close what it opened", "Escape")
            .frames("settle", 4)
            .step("right-click", rightClick)
            .waitFor("the menu is up", [menuItem](Driver& d) { return d.present(menuItem("Fit")); },
                     "a right-click opened no menu with Fit in it", 5.0)
            .check("the menu lists its items", [menuItem](Driver& d) -> std::optional<std::string> {
                for (const char* label : {"Add note here", "Fit", "Actual size", "Reveal in Finder"}) {
                    if (!d.present(menuItem(label))) {
                        return std::string("the menu has no ") + label;
                    }
                }
                return std::nullopt;
            })
            .click("Actual size", menuItem("Actual size"))
            .frames("settle", 4)
            .check("Actual size changed the view", [viewBefore](Driver& d) -> std::optional<std::string> {
                return d.create()->viewer().state().view == *viewBefore ? std::optional<std::string>("Actual size left the view as it was")
                                                                         : std::nullopt;
            })
            .step("right-click", rightClick)
            .waitFor("the menu is up", [menuItem](Driver& d) { return d.present(menuItem("Fit")); }, "no menu", 5.0)
            .click("Fit", menuItem("Fit"))
            .frames("settle", 4)
            .check("Fit fitted", [](Driver& d) -> std::optional<std::string> {
                return d.create()->viewer().state().view == ui::workspace::ViewTransform{}
                           ? std::nullopt
                           : std::optional<std::string>("Fit did not fit the picture");
            })
            .step("right-click", rightClick)
            .waitFor("the menu is up", [menuItem](Driver& d) { return d.present(menuItem("Fit")); }, "no menu", 5.0)
            .click("Add note here", menuItem("Add note here"))
            .frames("let the field open", 6)
            .check("a note field opened", [](Driver& d) -> std::optional<std::string> {
                return d.create()->notes().composing() ? std::nullopt
                                                        : std::optional<std::string>("Add note here opened no note field");
            })
            .key("close the note", "Escape")
            .frames("settle", 4)
            .step("watch Reveal", [revealed](Driver& d) {
                d.create()->reveal = [revealed](const std::filesystem::path& file) { *revealed = file; };
                return StepResult::done();
            })
            .step("right-click", rightClick)
            .waitFor("the menu is up", [menuItem](Driver& d) { return d.present(menuItem("Fit")); }, "no menu", 5.0)
            .click("Reveal in Finder", menuItem("Reveal in Finder"))
            .frames("settle", 4)
            .check("the host was asked to reveal the picture", [revealed](Driver& d) -> std::optional<std::string> {
                d.create()->reveal = nullptr;
                // The picture the viewer shows as A (other tests leave results in the project).
                std::string want;
                for (const auto& g : d.create()->results()) {
                    for (const auto& c : g.cards) {
                        if (c.job == d.create()->viewer().state().a) {
                            want = std::filesystem::path(c.image.empty() ? c.video : c.image).filename().string();
                        }
                    }
                }
                return !want.empty() && revealed->filename() == want
                           ? std::nullopt
                           : std::optional<std::string>("Reveal in Finder asked for '" + revealed->string() + "', not " + want);
            })
            // The results strip's card menu reveals the card's own file, not the one shown as A.
            .step("watch Reveal again", [revealed, otherCard](Driver& d) {
                *revealed = std::filesystem::path();
                d.create()->reveal = [revealed](const std::filesystem::path& file) { *revealed = file; };
                return otherCard(d).has_value() ? StepResult::done() : StepResult::fail("no second result card to try");
            })
            .step("right-click the other card", [otherCard](Driver& d) {
                const auto other = otherCard(d);
                return other ? d.click(withIndex(byId("###create.results", "##card"), other->first), 1)
                             : StepResult::fail("no second result card");
            })
            .waitFor("the card menu is up", [menuItem](Driver& d) { return d.present(menuItem("Compare against this (B)")); },
                     "no card menu", 5.0)
            .click("Reveal in Finder on the card", menuItem("Reveal in Finder"))
            .frames("settle", 4)
            .check("the host was asked for that card's own file", [revealed, otherCard](Driver& d) -> std::optional<std::string> {
                d.create()->reveal = nullptr;
                const auto other = otherCard(d);
                return other && revealed->filename() == other->second
                           ? std::nullopt
                           : std::optional<std::string>("the card's Reveal in Finder asked for '" + revealed->string() + "'");
            })
            .check("no error logged", noErrorsLogged);
        out.push_back(t.take());
    }
    // ADR-3356: dragging a box on a result asks which node is under it; that look at the scene at the result's moment is
    // seconds on a large project, and it must not hold the window. The field opens on the next frame whatever the look
    // costs, and no frame is long while it is made.
    {
        const auto stageRect = [](Driver& d) -> std::optional<ui::workspace::ViewRect> {
            const auto& panes = d.create()->viewer().panes();
            if (panes.empty() || !panes.front().ready) {
                return std::nullopt;
            }
            return panes.front().pane;
        };
        const auto mine = [](Driver& d) -> std::string {
            for (const auto& g : d.create()->results()) {
                for (const auto& c : g.cards) {
                    if (c.image.find("e2e-pick-") != std::string::npos && c.present) {
                        return c.job;
                    }
                }
            }
            return {};
        };
        struct Timing {
            std::chrono::steady_clock::time_point last{};
            std::chrono::steady_clock::time_point dragged{};
            bool started = false;
            bool dragDone = false;
            int framesAfterDrag = 0;
            int fieldAtFrame = -1;
            double worstMs = 0.0;
        };
        auto timing = std::make_shared<Timing>();
        T t("regress.pick-does-not-freeze", "regress",
            "dragging a box on a result opens the note field on the next frame, however long finding the node takes");
        t.screen("Create > Results viewer")
            .component("result viewer, note field, render.probe")
            .expect("with the look at the scene made to take 3 s, a Cmd + drag on a result opens the note field within a "
                    "frame or two and no frame takes 150 ms or more while the node is looked for")
            .tag("regress")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a still (render.capture)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("render.capture", {{"path", "renders/e2e-pick-1.png"},
                                                          {"time", 1.0},
                                                          {"history", "seek"},
                                                          {"width", 480},
                                                          {"height", 270}},
                                       &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("render.capture refused: " + err);
                  },
                  90.0)
            .waitFor("Results lists it", [mine](Driver& d) { return d.create() != nullptr && !mine(d).empty(); },
                     "the still in the rail", 120.0)
            .step("show it",
                  [mine](Driver& d) {
                      auto& st = d.create()->viewer().state();
                      st.picked = true;
                      st.a = mine(d);
                      st.b = st.a;
                      st.mode = ui::workspace::ViewMode::Single;
                      st.view = {};
                      return StepResult::done();
                  })
            .frames("the picture loads", 40)
            .step("the look at the scene takes 3 s", [](Driver&) {
                app::offline::setTestDelay(std::chrono::milliseconds(3000));
                // AVGEN_E2E_PICK_INLINE=1: the look is made on the frame thread, as before the worker; this test must go red.
                app::offline::setRunInline(std::getenv("AVGEN_E2E_PICK_INLINE") != nullptr);
                return StepResult::done();
            })
            .step("Cmd + drag, timing every frame",
                  [stageRect, timing](Driver& d) -> StepResult {
                      const auto now = std::chrono::steady_clock::now();
                      Timing& w = *timing;
                      if (!w.started) {
                          d.resetWorstFrame(); // the window starts here: the frames from the drag on
                      }
                      w.started = true;
                      w.last = now;
                      if (!w.dragDone) {
                          const auto r = stageRect(d);
                          if (!r) {
                              return StepResult::fail("no picture");
                          }
                          const StepResult s = d.cmdDrag(r->x + r->w * 0.3f, r->y + r->h * 0.3f,
                                                          r->x + r->w * 0.5f, r->y + r->h * 0.5f, 8);
                          if (s.state == StepState::Failed) {
                              return s;
                          }
                          if (s.state == StepState::Done) {
                              w.dragDone = true;
                              w.dragged = now;
                          }
                          return StepResult::running("dragging");
                      }
                      ++w.framesAfterDrag;
                      w.worstMs = d.worstFrameMs(); // the longest FRAME since the drag began, not the time between steps
                      if (w.fieldAtFrame < 0 && d.create()->notes().composing()) {
                          w.fieldAtFrame = w.framesAfterDrag;
                      }
                      return std::chrono::duration<double>(now - w.dragged).count() >= 3.5 ? StepResult::done()
                                                                                          : StepResult::running("the look is made");
                  },
                  60.0)
            .check("the field opened on the next frame or two",
                   [timing](Driver&) -> std::optional<std::string> {
                       if (timing->fieldAtFrame < 0) {
                           return std::string("the note field never opened");
                       }
                       if (timing->fieldAtFrame > 3) {
                           return fmt::format("the note field opened {} frame(s) after the drag", timing->fieldAtFrame);
                       }
                       return std::nullopt;
                   })
            .check("no frame was long while the node was looked for",
                   [timing](Driver& d) -> std::optional<std::string> {
                       d.note(fmt::format("worst frame {:.1f} ms", timing->worstMs));
                       if (timing->worstMs >= 150.0) {
                           return fmt::format("a frame took {:.0f} ms while the node was looked for", timing->worstMs);
                       }
                       return std::nullopt;
                   })
            .cleanup("no delay", [](Driver&) {
                app::offline::setTestDelay(std::chrono::milliseconds(0));
                app::offline::setRunInline(false);
                return StepResult::done();
            })
            .key("close the note", "Escape")
            .frames("settle", 4);
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
