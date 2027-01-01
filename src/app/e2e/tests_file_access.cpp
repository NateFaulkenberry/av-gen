// What the assistant may read, and attached archives (ADR-3085..3089): the launch Studio gives Claude Code, Settings >
// Claude > Readable folders driven with real input, and a zip attached in Create unpacked into references/.
//
// Every Studio here runs the fake `claude` (never an account) with a scratch HOME, so "~/Desktop" is the scratch one.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace avgen::app::e2e {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr const char* kThread = "###create.thread"; // Create's conversation and composer
constexpr const char* kAssets = "###inspect.assets"; // Inspect > Assets (ADR-3041's References group)

// A row of the References group: its label is the path inside references/, then "##ref-".
bool referenceRowShown(Driver& d, const std::string& name) {
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kAssets) && it.reachable() &&
            it.label.rfind(name + "##ref-", 0) == 0) {
            return true;
        }
    }
    return false;
}

fs::path home() {
    const char* h = std::getenv("HOME");
    return fs::path(h != nullptr ? h : "/nonexistent");
}

fs::path real(const fs::path& p) {
    std::error_code ec;
    const fs::path r = fs::weakly_canonical(p, ec);
    return ec ? p : r;
}

void writeBytes(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

// A stored (uncompressed) zip, written here so no binary fixture is committed. `mode` per entry (0 = 0644).
std::string storedZip(const std::vector<std::tuple<std::string, std::string, unsigned>>& entries) {
    const auto crc32 = [](const std::string& s) {
        std::uint32_t c = 0xffffffffu;
        for (const unsigned char b : s) {
            c ^= b;
            for (int k = 0; k < 8; ++k) {
                c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
            }
        }
        return ~c;
    };
    const auto u16 = [](std::string& s, std::uint32_t v) {
        s += static_cast<char>(v & 0xff);
        s += static_cast<char>((v >> 8) & 0xff);
    };
    const auto u32 = [&u16](std::string& s, std::uint32_t v) {
        u16(s, v & 0xffff);
        u16(s, v >> 16);
    };
    std::string body;
    std::string central;
    for (const auto& [name, data, mode] : entries) {
        const std::uint32_t crc = crc32(data);
        const auto offset = static_cast<std::uint32_t>(body.size());
        body += "PK\x03\x04";
        u16(body, 20);
        u16(body, 0x0800);
        u16(body, 0);
        u16(body, 0);
        u16(body, 0x21);
        u32(body, crc);
        u32(body, static_cast<std::uint32_t>(data.size()));
        u32(body, static_cast<std::uint32_t>(data.size()));
        u16(body, static_cast<std::uint32_t>(name.size()));
        u16(body, 0);
        body += name + data;
        central += "PK\x01\x02";
        u16(central, 0x031E);
        u16(central, 20);
        u16(central, 0x0800);
        u16(central, 0);
        u16(central, 0);
        u16(central, 0x21);
        u32(central, crc);
        u32(central, static_cast<std::uint32_t>(data.size()));
        u32(central, static_cast<std::uint32_t>(data.size()));
        u16(central, static_cast<std::uint32_t>(name.size()));
        for (int i = 0; i < 4; ++i) {
            u16(central, 0);
        }
        u32(central, (0100000u | (mode == 0 ? 0644u : mode)) << 16);
        u32(central, offset);
        central += name;
    }
    std::string out = body + central + "PK\x05\x06";
    u16(out, 0);
    u16(out, 0);
    u16(out, static_cast<std::uint32_t>(entries.size()));
    u16(out, static_cast<std::uint32_t>(entries.size()));
    u32(out, static_cast<std::uint32_t>(central.size()));
    u32(out, static_cast<std::uint32_t>(body.size()));
    u16(out, 0);
    return out;
}

std::string fakeLog(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The last launch's argv and agents definitions, from the fake claude's log.
struct Launch {
    std::vector<std::string> argv;
    json agents = json::object();
};
Launch lastLaunch(Driver& d) {
    Launch out;
    std::istringstream lines(fakeLog(d));
    std::string line;
    while (std::getline(lines, line)) {
        const json r = json::parse(line, nullptr, false);
        if (r.is_discarded()) {
            continue;
        }
        if (r.value("event", "") == "start" && r.contains("argv")) {
            out.argv = r["argv"].get<std::vector<std::string>>();
        } else if (r.value("event", "") == "agents" && r.contains("definitions")) {
            out.agents = r["definitions"];
        }
    }
    return out;
}

std::string flag(const std::vector<std::string>& argv, const std::string& name) {
    const auto it = std::find(argv.begin(), argv.end(), name);
    return it == argv.end() || it + 1 == argv.end() ? std::string{} : *(it + 1);
}

std::vector<std::string> flags(const std::vector<std::string>& argv, const std::string& name) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == name) {
            out.push_back(argv[i + 1]);
        }
    }
    return out;
}

std::string rule(const fs::path& p) { return "Read(/" + p.string() + "/**)"; }

json settingsDoc() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(fs::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    return json::parse(in, nullptr, false);
}

std::vector<std::string> savedFolders() {
    const json doc = settingsDoc();
    if (doc.is_discarded() || !doc.contains("claude") || !doc["claude"].contains("readableFolders")) {
        return {"<absent>"};
    }
    return doc["claude"]["readableFolders"].get<std::vector<std::string>>();
}

bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

// What every launch must carry: the listing tools, and each closed place as a deny rule.
std::optional<std::string> closedPlacesProblem(const Launch& l) {
    if (l.argv.empty()) {
        return std::string("the fake claude logged no launch");
    }
    const std::string tools = "Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch";
    if (flag(l.argv, "--tools") != tools + (flag(l.argv, "--agents").empty() ? "" : ",TaskStop")) {
        return "--tools is " + flag(l.argv, "--tools");
    }
    const std::string denied = flag(l.argv, "--disallowedTools");
    for (const char* rel : {".claude", "Library/Keychains", ".ssh", ".aws", ".config/gh", "Library/Application Support/avgen"}) {
        if (denied.find(rule(home() / rel)) == std::string::npos) {
            return fmt::format("--disallowedTools has no {} (it is: {})", rule(home() / rel), denied);
        }
    }
    if (const char* prefs = std::getenv("AVGEN_PREFS_DIR"); prefs != nullptr && denied.find(rule(fs::path(prefs).lexically_normal())) == std::string::npos) {
        return "--disallowedTools does not close the preferences folder: " + denied;
    }
#ifdef AVGEN_SOURCE_DIR
    // The app's own content: no role may Read, Glob or Grep it (the owner's decision of 2026-12-19).
    for (const char* rel : {"assets", "examples"}) {
        const fs::path folder = fs::path(AVGEN_SOURCE_DIR) / rel;
        if (fs::is_directory(folder) && denied.find(rule(folder.lexically_normal())) == std::string::npos) {
            return fmt::format("--disallowedTools does not close the app's {} (it is: {})", rule(folder), denied);
        }
    }
#endif
    const std::string allowed = flag(l.argv, "--allowedTools");
    if (allowed.find(",Glob") != std::string::npos || allowed.find(",Grep") != std::string::npos) {
        return "--allowedTools allows Glob or Grep everywhere: " + allowed;
    }
    for (const char* banned : {"Bash", "Edit", "Write"}) {
        if (flag(l.argv, "--tools").find(banned) != std::string::npos) {
            return std::string("--tools has ") + banned;
        }
    }
    // The engine agent lists and searches; the art agent keeps Read, guarded to the project.
    if (!l.agents.contains("engine") || !l.agents.contains("art")) {
        return "the agents file lacks the engine or art agent: " + l.agents.dump();
    }
    const json& et = l.agents["engine"]["tools"];
    if (std::find(et.begin(), et.end(), "Glob") == et.end() || std::find(et.begin(), et.end(), "Grep") == et.end()) {
        return "the engine agent has no Glob or Grep: " + et.dump();
    }
    const json& at = l.agents["art"]["tools"];
    if (std::find(at.begin(), at.end(), "Glob") != at.end() || std::find(at.begin(), at.end(), "Grep") != at.end()) {
        return "the art agent gained Glob or Grep: " + at.dump();
    }
    if (l.agents["art"].dump().find("agent-read-guard") == std::string::npos) {
        return "the art agent has no read guard hook: " + l.agents["art"].dump();
    }
    return std::nullopt;
}

// The fake claude's record of one tool result, by its call id, or null.
json toolResult(Driver& d, const std::string& id) {
    std::istringstream lines(fakeLog(d));
    std::string line;
    json found;
    while (std::getline(lines, line)) {
        const json rec = json::parse(line, nullptr, false);
        if (rec.is_object() && rec.value("event", "") == "tool_result" && rec.value("id", "") == id) {
            found = rec;
        }
    }
    return found;
}

std::string readBytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Another project's model, in a folder the assistant may read by default: one triangle, its buffer beside it.
fs::path otherModel() {
    return home() / "Documents" / "AV Gen" / "E2E Other" / "assets" / "models" / "lantern" / "lantern.gltf";
}

const std::string kLantern =
    R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
    R"("meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],)"
    R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],)"
    R"("bufferViews":[{"buffer":0,"byteLength":36}],"buffers":[{"uri":"parts/lantern.bin","byteLength":36}]})";

std::string lanternBin() {
    const float tri[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    return {reinterpret_cast<const char*>(tri), sizeof tri};
}

// Closes Settings with its title bar's close button (a real click): Escape does not reach it once focus has moved to
// a nested child, which left it over the next test's workspace.
StepResult closeSettings(Driver& d) {
    ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
    if (!d.windowOpen(kSettings) || w == nullptr) {
        return StepResult::done();
    }
    const ImGuiStyle& st = ImGui::GetStyle();
    const float size = ImGui::GetFontSize();
    return d.clickAt(w->Pos.x + w->Size.x - st.FramePadding.x - size * 0.5f, w->Pos.y + st.FramePadding.y + size * 0.5f);
}

// Wheels Settings > Claude down, one notch at a time, until "Add folder..." is wholly in view: how far that is depends on
// what the page shows around the list of folders.
StepResult scrollToAddFolder(Driver& d) {
    const ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
    if (w == nullptr) {
        return StepResult::fail("Settings has no window");
    }
    if (d.phase() == 0) {
        if (const auto* button = d.find(exactly(kSettings, "Add folder...")); button != nullptr && button->rect.y1 <= button->clip.y1) {
            d.setNum("_notches", 0.0);
            return StepResult::done();
        }
        d.setNum("_notches", d.num("_notches") + 1.0);
        if (d.num("_notches") > 80.0) {
            return StepResult::fail("Settings > Claude has no Add folder... button");
        }
    }
    const StepResult r = d.scroll(w->Pos.x + w->Size.x * 0.7f, w->Pos.y + w->Size.y * 0.6f, -1.0f, 1);
    if (r.state != StepState::Done) {
        return r;
    }
    d.setPhase(0);
    return StepResult::running("scrolling to Add folder...");
}

StepResult waitForSaved(Driver& d, const std::function<bool(const std::vector<std::string>&)>& ok, const std::string& what) {
    const auto now = savedFolders();
    if (ok(now)) {
        return StepResult::done();
    }
    if (d.phase() < 300) {
        d.setPhase(d.phase() + 1);
        return StepResult::running("waiting for " + what);
    }
    std::string list;
    for (const auto& s : now) {
        list += s + "; ";
    }
    return StepResult::fail("settings.json readableFolders is [" + list + "], not " + what);
}

// Every asset the assistant's session lists for `tool` and `args`, page by page.
std::vector<std::string> listedPaths(Driver& d, const std::string& tool, json args, std::string& error) {
    std::vector<std::string> out;
    for (int page = 0; page < 100; ++page) {
        const json r = d.callAssistantTool(tool, args, &error);
        if (r.is_null()) {
            return out;
        }
        for (const json& a : r.value("assets", json::array())) {
            out.push_back(a.value("path", std::string{}));
        }
        if (!r.contains("nextOffset") || !r["nextOffset"].is_number()) {
            break;
        }
        args["offset"] = r["nextOffset"];
    }
    return out;
}

// A path the agents may be offered: the open project's, and nothing else while no folder is named (ADR-3449). Compared
// resolved, so a link into the app's tree is caught.
bool offerable(Driver& d, const std::string& path) {
    const fs::path p = real(path);
    std::vector<fs::path> allowed;
    if (const fs::path file = d.projectFile(); !file.empty()) {
        allowed.push_back(real(file.parent_path()));
    }
    for (const fs::path& a : allowed) {
        const auto rel = p.lexically_relative(a);
        if (!rel.empty() && *rel.begin() != "..") {
            return true;
        }
    }
    return false;
}

// One of the app's own asset files, for the read checks: the first model, image or sound under its assets/ that is a file
// of its own (a worktree may link its assets in from elsewhere, and a link out of the folder is refused to anyone).
fs::path appAssetFile() {
#ifdef AVGEN_SOURCE_DIR
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(fs::path(AVGEN_SOURCE_DIR) / "assets",
                                                          fs::directory_options::skip_permission_denied, ec)) {
        const std::string ext = e.path().extension().string();
        if (!e.is_symlink(ec) && e.is_regular_file(ec) && (ext == ".glb" || ext == ".hdr" || ext == ".png" || ext == ".wav")) {
            return e.path();
        }
    }
#endif
    return {};
}

} // namespace

void addFileAccessTests(std::vector<TestDef>& out) {
    // The owner's decision of 2026-12-19 (ADR-3101 amendment): Studio's agents are offered nothing that ships with the
    // app. A listing and a search return only the open project's files; the assistant's session
    // (every role's calls go through it) refuses to read one of the app's asset files; the person's own session still can.
    out.push_back(
        T("regress.agents-offered-no-app-assets", "regress", "Studio's agents are offered none of the app's own assets")
            .screen("Create (the assistant's session)")
            .component("asset.list, asset.search, asset.get, asset.inspect")
            .expect("asset.list (every page, every source) and asset.search return only the project's files, not "
                    "those in Downloads; asset.get and asset.inspect of an app asset are refused for the assistant (and so "
                    "for every role); the person's session still reads it")
            .tag("regress")
            .tag("file-access")
            .step("project", needProject, 20.0)
            .step("a file in the project, and one in Downloads",
                  [](Driver& d) {
                      writeBytes(home() / "Downloads" / "my-sound.wav", "RIFF");
                      writeBytes(d.projectFile().parent_path() / "assets" / "audio" / "ours.wav", "RIFF");
                      return StepResult::done();
                  })
            .check("listings never name an app asset",
                   [](Driver& d) -> std::optional<std::string> {
                       std::size_t seen = 0;
                       for (const json& call : {json{{"t", "asset.list"}, {"a", json{{"limit", 200}}}},
                                                json{{"t", "asset.list"}, {"a", json{{"limit", 200}, {"source", "builtin"}}}},
                                                json{{"t", "asset.list"}, {"a", json{{"limit", 200}, {"source", "external"}}}},
                                                json{{"t", "asset.search"}, {"a", json{{"query", "glb"}, {"limit", 200}}}},
                                                json{{"t", "asset.search"}, {"a", json{{"query", "hdr"}, {"limit", 200}}}},
                                                json{{"t", "asset.search"}, {"a", json{{"query", "texture"}, {"limit", 200}}}},
                                                json{{"t", "asset.search"}, {"a", json{{"query", "audio"}, {"limit", 200}}}},
                                                json{{"t", "asset.search"}, {"a", json{{"query", "scene"}, {"limit", 200}}}}}) {
                           std::string error;
                           const auto paths = listedPaths(d, call["t"], call["a"], error);
                           if (!error.empty()) {
                               return fmt::format("{} {} refused: {}", call["t"].get<std::string>(), call["a"].dump(), error);
                           }
                           for (const std::string& p : paths) {
                               if (!offerable(d, p)) {
                                   return fmt::format("{} {} offered {}", call["t"].get<std::string>(), call["a"].dump(), p);
                               }
                           }
                           seen += paths.size();
                       }
                       if (seen == 0) {
                           return std::string("nothing was listed at all, not even the project's ours.wav");
                       }
                       return std::nullopt;
                   })
            .check("an app asset is refused to the assistant, read by the person",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path file = appAssetFile();
                       if (file.empty()) {
                           return std::string("the app has no asset file to try");
                       }
                       for (const char* tool : {"asset.get", "asset.inspect"}) {
                           std::string error;
                           const json r = d.callAssistantTool(tool, json{{"id", file.string()}}, &error);
                           if (!r.is_null()) {
                               return fmt::format("the assistant's {} read {}: {}", tool, file.string(), r.dump().substr(0, 300));
                           }
                       }
                       std::string error;
                       if (d.callTool("asset.get", json{{"id", file.string()}}, &error).is_null()) {
                           return fmt::format("the person's own asset.get of {} failed: {}", file.string(), error);
                       }
                       return std::nullopt;
                   })
            .take());

    // ADR-3085/3086: the orchestrator's launch does not read the Desktop unless the person lists it, lists and searches with Glob and Grep, and
    // carries a deny rule for every closed place; the engine agent lists too; the art agent is guarded to the project.
    out.push_back(
        T("regress.claude-desktop-readable", "regress", "The assistant does not read the Desktop by default, and never the closed places")
            .screen("Create > composer")
            .component("the claude launch")
            .expect("the launch has no Read rule or --add-dir for ~/Desktop, offers Glob and Grep scoped by Read, and "
                    "denies ~/.claude, ~/Library/Keychains, ~/.ssh, ~/.aws, ~/.config/gh, Studio's preferences; the engine "
                    "agent has Glob and Grep, the art agent a read guard")
            .tag("regress")
            .tag("file-access")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("a Desktop to read",
                  [](Driver&) {
                      writeBytes(home() / "Desktop" / "refs-on-desktop" / "brief.txt", "a brief");
                      return StepResult::done();
                  })
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThread, "##message"), "hello desktop")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("claude got the message", [](Driver& d) { return fakeLog(d).find("hello desktop") != std::string::npos; },
                     "the orchestrator to receive the message", 30.0)
            .check("the launch does not read the Desktop",
                   [](Driver& d) -> std::optional<std::string> {
                       const Launch l = lastLaunch(d);
                       const fs::path desktop = real(home() / "Desktop");
                       if (flag(l.argv, "--allowedTools").find(rule(desktop)) != std::string::npos) {
                           return "--allowedTools has " + rule(desktop) + " with no one asking for it";
                       }
                       if (has(flags(l.argv, "--add-dir"), desktop.string())) {
                           return "--add-dir " + desktop.string() + " with no one asking for it";
                       }
                       return closedPlacesProblem(l);
                   })
            .take());

    // ADR-3192: a model from another project in a readable folder: listed and inspected there by the orchestrator, imported
    // by the art agent, placed; a model outside every readable folder is refused in the same request.
    out.push_back(
        T("regress.import-from-another-project", "regress", "The assistant brings a model in from another project")
            .screen("Create > composer")
            .component("asset.list_importable, asset.inspect, asset.import")
            .expect("typing the request and pressing Send lists and inspects the model where it is, copies it and its buffer "
                    "into assets/models/lantern/, places it, refuses the one outside the readable folders, and leaves the "
                    "other project exactly as it was")
            .tag("regress")
            .tag("file-access")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("another project, and a folder nobody listed",
                  [](Driver&) {
                      writeBytes(otherModel(), kLantern);
                      writeBytes(otherModel().parent_path() / "parts" / "lantern.bin", lanternBin());
                      writeBytes(home() / "Documents" / "Private" / "private.gltf", kLantern);
                      writeBytes(home() / "Documents" / "Private" / "parts" / "lantern.bin", lanternBin());
                      return StepResult::done();
                  })
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThread, "##message"), "Bring the lantern in from my other project")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the model is placed", [](Driver& d) { return !toolResult(d, "e2e_iro_place").is_null(); },
                     "asset.import by the art agent and scene.create_node to finish", 120.0)
            .check("the calls answered as they should",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* id : {"e2e_iro_list", "e2e_iro_inspect", "e2e_iro_import", "e2e_iro_place"}) {
                           const json r = toolResult(d, id);
                           if (!r.is_object() || r.value("isError", true)) {
                               return fmt::format("{} failed: {}", id, r.dump().substr(0, 600));
                           }
                       }
                       const json refused = toolResult(d, "e2e_iro_private");
                       if (!refused.is_object() || !refused.value("isError", false) || refused.dump().find("PERMISSION_DENIED") == std::string::npos) {
                           return "the model outside the readable folders was not refused: " + refused.dump().substr(0, 600);
                       }
                       return std::nullopt;
                   })
            .check("the copy is the project's own, and the other project is untouched",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path models = d.projectFile().parent_path() / "assets" / "models";
                       for (const char* rel : {"lantern.gltf", "parts/lantern.bin"}) {
                           const fs::path copy = models / "lantern" / rel;
                           if (!fs::is_regular_file(fs::symlink_status(copy))) {
                               return "not copied: " + copy.string();
                           }
                       }
                       if (fs::exists(models / "private")) {
                           return std::string("the refused model left files behind");
                       }
                       std::size_t files = 0;
                       for (const auto& e : fs::recursive_directory_iterator(home() / "Documents" / "AV Gen")) {
                           files += e.is_regular_file() ? 1 : 0;
                       }
                       if (files != 2 || readBytes(otherModel()) != kLantern ||
                           readBytes(otherModel().parent_path() / "parts" / "lantern.bin") != lanternBin()) {
                           return std::string("the other project changed");
                       }
                       return std::nullopt;
                   })
            .take());

    // ADR-3085: Settings > Claude > Readable folders with the pointer: add a folder through the picker, a closed place is
    // refused, remove the Desktop; each change is saved and reaches the next launch.
    out.push_back(
        T("regress.settings-readable-folders", "regress", "Settings > Claude > Readable folders: add, refuse, remove")
            .screen("Settings > Claude > Readable folders")
            .component("Add folder..., Remove")
            .expect("the Desktop is not listed until Add folder... picks it; a folder inside ~/.ssh is refused and not "
                    "saved; Remove takes the Desktop out; the next launch allows the new folder, not the Desktop, and still denies ~/.ssh")
            .tag("regress")
            .tag("real-input")
            .tag("file-access")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("folders to pick",
                  [](Driver&) {
                      writeBytes(home() / "Moodboards" / "one.txt", "one");
                      writeBytes(home() / ".ssh" / "keys-here" / "id_test", "not a key");
                      writeBytes(home() / "Desktop" / "x.txt", "x");
                      return StepResult::done();
                  })
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .step("scroll to Add folder...", scrollToAddFolder, 30.0)
            .frames("settled", 4)
            .check("the Desktop is not listed by default",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!d.present(exactly(kSettings, "Add folder..."))) {
                           return std::string("Settings > Claude has no Add folder... button");
                       }
                       for (const std::string& f : savedFolders()) {
                           if (f == "~/Desktop") {
                               return std::string("the Desktop is listed before anyone added it");
                           }
                       }
                       return std::nullopt;
                   })
            .step("the picker's answer: the Desktop, by hand",
                  [](Driver& d) {
                      d.answerNextDialog((home() / "Desktop").string());
                      return StepResult::done();
                  })
            .click("Add folder... (adds the Desktop)", exactly(kSettings, "Add folder..."))
            .step("the Desktop is saved",
                  [](Driver& d) { return waitForSaved(d, [](const auto& v) { return has(v, "~/Desktop"); }, "~/Desktop"); },
                  15.0)
            .step("the picker's answer: Moodboards",
                  [](Driver& d) {
                      d.answerNextDialog((home() / "Moodboards").string());
                      return StepResult::done();
                  })
            .click("Add folder...", exactly(kSettings, "Add folder..."))
            .step("Moodboards is saved",
                  [](Driver& d) { return waitForSaved(d, [](const auto& v) { return has(v, "~/Moodboards"); }, "~/Moodboards"); },
                  15.0)
            .step("the picker's answer: a folder inside ~/.ssh",
                  [](Driver& d) {
                      d.answerNextDialog((home() / ".ssh" / "keys-here").string());
                      return StepResult::done();
                  })
            .click("Add folder... again", exactly(kSettings, "Add folder..."))
            .frames("applies", 8)
            .check("the closed place was refused",
                   [](Driver&) -> std::optional<std::string> {
                       for (const std::string& f : savedFolders()) {
                           if (f.find(".ssh") != std::string::npos) {
                               return "a folder inside ~/.ssh was saved: " + f;
                           }
                       }
                       return std::nullopt;
                   })
            .click("Remove the Desktop", exactly(kSettings, "Remove", 1))
            .step("the Desktop is gone from the settings",
                  [](Driver& d) {
                      return waitForSaved(d, [](const auto& v) { return !has(v, "~/Desktop") && has(v, "~/Moodboards"); },
                                          "[~/Moodboards] without ~/Desktop");
                  },
                  15.0)
            .step("close Settings", closeSettings)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThread, "##message"), "hello moodboards")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("claude got the message", [](Driver& d) { return fakeLog(d).find("hello moodboards") != std::string::npos; },
                     "the orchestrator to receive the message", 30.0)
            .check("the engine's asset tools look in Moodboards, and no longer on the Desktop",
                   [](Driver& d) -> std::optional<std::string> {
                       std::string error;
                       if (d.callAssistantTool("asset.list_importable", json{{"folder", (home() / "Moodboards").string()}}, &error)
                               .is_null()) {
                           return "asset.list_importable refused Moodboards: " + error;
                       }
                       if (!d.callAssistantTool("asset.list_importable", json{{"folder", (home() / "Desktop").string()}}, &error)
                                .is_null()) {
                           return std::string("asset.list_importable still lists the Desktop after it was removed");
                       }
                       return std::nullopt;
                   })
            .check("the launch reads Moodboards, not the Desktop, and still denies the closed places",
                   [](Driver& d) -> std::optional<std::string> {
                       const Launch l = lastLaunch(d);
                       const std::string allowed = flag(l.argv, "--allowedTools");
                       if (allowed.find(rule(real(home() / "Moodboards"))) == std::string::npos) {
                           return "--allowedTools has no Moodboards rule: " + allowed;
                       }
                       if (allowed.find(rule(real(home() / "Desktop"))) != std::string::npos ||
                           has(flags(l.argv, "--add-dir"), real(home() / "Desktop").string())) {
                           return "the Desktop is still readable after it was removed: " + allowed;
                       }
                       return closedPlacesProblem(l);
                   })
            // Put the default back for whatever runs after, through the same controls.
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown again", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .step("scroll to Add folder...", scrollToAddFolder, 30.0)
            .frames("settled", 4)
            .click("Remove Moodboards", exactly(kSettings, "Remove", 1))
            .step("only the default",
                  [](Driver& d) {
                      return waitForSaved(d,
                                          [](const auto& v) { return v == std::vector<std::string>{"~/Documents/AV Gen"}; },
                                          "[~/Documents/AV Gen]");
                  },
                  15.0)
            .step("close Settings", closeSettings)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .take());

    // ADR-3088: a zip attached in Create is unpacked into references/<name>/ (kept beside it), a second attach of the same
    // archive gets references/<name>-2/, and the orchestrator is told the unpacked files.
    out.push_back(
        T("regress.create-attach-archive", "regress", "Create's Attach unpacks a zip into references/")
            .screen("Create > composer")
            .component("Attach button, attachment chips, Send, Inspect > Assets References group")
            .expect("a zip attached through Attach is unpacked into references/<name>/ with the zip kept, names that differ only "
                    "by case both kept, no executable bit; the same zip again unpacks into references/<name>-2/; Send names "
                    "the unpacked files; Inspect > Assets lists both unpacked folders under References")
            .tag("regress")
            .tag("real-input")
            .tag("file-access")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a zip to attach, and the dialog's answer",
                  [](Driver& d) {
                      const fs::path zip = home() / "Desktop" / "attach-archive" / "pack.zip";
                      writeBytes(zip, storedZip({{"board/a.png", std::string("\x89PNG\r\n\x1a\n", 8) + "tiny", 0},
                                                 {"notes.txt", "lower", 0},
                                                 {"NOTES.txt", "upper", 0},
                                                 {"run.sh", "#!/bin/sh\necho hi\n", 0755}}));
                      d.answerNextDialog(zip.string());
                      return StepResult::done();
                  })
            .click("Attach", exactly(kThread, "Attach"))
            .waitFor("one chip, unpacked",
                     [](Driver& d) {
                         const auto got = d.create()->attachments();
                         return got.size() == 1 && !got[0].empty() &&
                                fs::is_regular_file(d.projectFile().parent_path() / "references" / "pack" / "notes.txt");
                     },
                     "the zip to be attached and unpacked", 30.0)
            .check("unpacked into references/pack/, the zip kept, nothing executable",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path refs = d.projectFile().parent_path() / "references";
                       for (const char* want : {"pack.zip", "pack/board/a.png", "pack/notes.txt", "pack/NOTES-2.txt", "pack/run.sh"}) {
                           if (!fs::is_regular_file(refs / want)) {
                               return fmt::format("references/{} is not there", want);
                           }
                       }
                       std::ifstream lower(refs / "pack/notes.txt");
                       std::string text;
                       std::getline(lower, text);
                       if (text != "lower") {
                           return "references/pack/notes.txt holds '" + text + "', not the first entry's bytes";
                       }
                       struct stat st {};
                       if (::stat((refs / "pack/run.sh").c_str(), &st) != 0 || (st.st_mode & 0111) != 0) {
                           return std::string("references/pack/run.sh kept an executable bit");
                       }
                       return std::nullopt;
                   })
            .step("the same zip again",
                  [](Driver& d) {
                      d.answerNextDialog((home() / "Desktop" / "attach-archive" / "pack.zip").string());
                      return StepResult::done();
                  })
            .click("Attach again", exactly(kThread, "Attach"))
            .waitFor("a second chip, unpacked beside the first",
                     [](Driver& d) {
                         return d.create()->attachments().size() == 2 &&
                                fs::is_regular_file(d.projectFile().parent_path() / "references" / "pack-2" / "notes.txt");
                     },
                     "the second attach", 30.0)
            .check("the first unpacking is untouched",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path refs = d.projectFile().parent_path() / "references";
                       if (!fs::is_regular_file(refs / "pack-2.zip") || !fs::is_regular_file(refs / "pack/board/a.png")) {
                           return std::string("references/pack-2.zip or references/pack/board/a.png is missing");
                       }
                       return std::nullopt;
                   })
            .type("a message", byId(kThread, "##message"), "use the pack")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the orchestrator was told the unpacked files",
                     [](Driver& d) {
                         const std::string log = fakeLog(d);
                         return log.find("references/pack/board/a.png") != std::string::npos &&
                                log.find("references/pack-2/notes.txt") != std::string::npos;
                     },
                     "the orchestrator to receive the unpacked paths", 30.0)
            // ADR-3041: Inspect > Assets lists references/, so what was unpacked shows there too. An earlier "last" test
            // may leave Settings open over the workspace; it is closed first so it cannot take the clicks.
            .step("Settings closed", closeSettings)
            .waitFor("no Settings window", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("show Assets",
                  [](Driver& d) {
                      return d.present(in(kAssets, "Refresh")) ? StepResult::done()
                                                               : clickDockTab(d, "Assets", kAssets);
                  })
            .type("search board", byId(kAssets, "##asset-search"), "board")
            .waitFor("both unpacked folders in the References group",
                     [](Driver& d) {
                         return referenceRowShown(d, "pack/board/a.png") && referenceRowShown(d, "pack-2/board/a.png");
                     },
                     "References rows for pack/board/a.png and pack-2/board/a.png", 15.0)
            .type("clear the search", byId(kAssets, "##asset-search"), "")
            .take());
}

} // namespace avgen::app::e2e
