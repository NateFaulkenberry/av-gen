#include "ai/character_lane.hpp"

#include "ai/art_lane.hpp"
#include "ai/painter_lane.hpp"
#include "ai/performance_check.hpp"
#include "ai/performance_format.hpp"
#include "ai/run_files.hpp"
#include "core/hash.hpp"
#include "core/project_folder.hpp"
#include "seq/sequence.hpp"
#include "seq/travel.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <sys/stat.h>
#include <fcntl.h>
#include <stdio.h> // renameat
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>

namespace avgen::ai {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::uintmax_t kModelCap = 256u << 20;
constexpr std::size_t kRecordCap = 1u << 20;  // character.json, motion.json, performance.json, published.json
constexpr std::size_t kMadeCap = 32u << 20;   // made.json: every joint, every frame
constexpr std::size_t kAnswerCap = 1u << 20;
constexpr std::size_t kMostMotions = 200;
constexpr std::size_t kMostPublished = 40;
constexpr std::size_t kMostNames = 1000;
constexpr int kMostTakes = 999;
constexpr const char* kLiveWhy = "Blender makes it, and a show needs the whole machine";

const std::vector<std::string> kFindings{"foot_slide", "foot_moves", "hover", "turn", "jump", "shake", "head_step", "arm_turn", "wrist", "elbow", "elbow_round", "arms_part",
                                         "inside", "behind", "stretch", "floor", "reach", "loop", "length", "engine", "gaze", "face", "meet", "through",
                                         "hand_rest", "hand_out", "hand_early"};
const std::vector<std::string> kRoles = [] {
    std::vector<std::string> out{"hips", "neck", "head"};
    for (const char* s : {"L", "R"}) {
        for (const char* r : {"shoulder", "upperarm", "forearm", "hand", "thigh", "shin", "foot", "toe"}) {
            out.push_back(fmt::format("{}.{}", r, s));
        }
        for (const char* f : {"thumb", "index", "middle", "ring", "pinky"}) {
            for (int i = 1; i <= 3; ++i) {
                out.push_back(fmt::format("{}{}.{}", f, i, s));
            }
        }
    }
    return out;
}();

// What a tool refuses with, thrown from wherever it is found out and answered by callCharacterTool.
struct Refusal {
    ToolError error;
};
[[noreturn]] void refuse(ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    throw Refusal{ToolError{code, std::move(message), std::move(recovery), std::move(details)}};
}
[[noreturn]] void bad(std::string message, std::string recovery = {}) {
    refuse(ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery));
}

// ---- arguments ----

void onlyKeys(const json& args, const std::vector<std::string>& keys) {
    if (!args.is_object()) {
        bad("the arguments are not an object");
    }
    for (const auto& [k, unused] : args.items()) {
        if (std::ranges::find(keys, k) == keys.end()) {
            bad(fmt::format("there is no argument '{}'; it takes {}", shortText(k, 40), fmt::join(keys, ", ")));
        }
    }
}

std::string plainName(const json& args, const char* key) {
    const auto it = args.find(key);
    if (it == args.end() || !it->is_string() || !plainAssetName(it->get<std::string>())) {
        bad(fmt::format("`{}` is not a plain name", key), "letters, digits, - and _, at most 64");
    }
    return it->get<std::string>();
}

std::string text(const json& args, const char* key, std::size_t most, bool needed) {
    const auto it = args.find(key);
    if (it == args.end() && !needed) {
        return {};
    }
    if (it == args.end() || !it->is_string() || it->get<std::string>().empty() || it->get<std::string>().size() > most) {
        bad(fmt::format("`{}` is not a text of 1 to {} characters", key, most));
    }
    auto s = it->get<std::string>();
    if (std::ranges::any_of(s, [](unsigned char c) { return c < 0x20 || c == 0x7F; })) {
        bad(fmt::format("`{}` holds a line break or a control character", key));
    }
    return s;
}

double asked(const json& args, const char* key, double lo, double hi, double otherwise) {
    const auto it = args.find(key);
    if (it == args.end()) {
        return otherwise;
    }
    if (!it->is_number() || !std::isfinite(it->get<double>()) || it->get<double>() < lo || it->get<double>() > hi) {
        bad(fmt::format("`{}` is not a number from {} to {}", key, lo, hi));
    }
    return it->get<double>();
}

// {part: bone, "spine": [bones]}; whether the bones are there is the skeleton's to say.
json rolesArgument(const json& given) {
    if (!given.is_object() || given.size() > kRoles.size() + 1) {
        bad("`roles` is not an object of parts and bone names");
    }
    json out = json::object();
    const auto bone = [](const json& b, const std::string& part) {
        if (!b.is_string() || b.get<std::string>().empty() || b.get<std::string>().size() > 200) {
            bad(fmt::format("`roles.{}` is not a bone's name", part));
        }
        return b;
    };
    for (const auto& [part, b] : given.items()) {
        if (part == "spine") {
            if (!b.is_array() || b.empty() || b.size() > 12) {
                bad("`roles.spine` is not a list of 1 to 12 bones, from the hips up");
            }
            for (const json& one : b) {
                out["spine"].push_back(bone(one, "spine"));
            }
        } else if (std::ranges::find(kRoles, part) == kRoles.end()) {
            bad(fmt::format("`roles` has no part '{}'", shortText(part, 40)),
                "hips, neck, head, spine (a list), and with .L or .R: shoulder, upperarm, forearm, hand, thigh, shin, foot, toe, "
                "thumb1 to 3, index1 to 3, middle1 to 3, ring1 to 3, pinky1 to 3");
        } else {
            out[part] = b.is_null() ? json(nullptr) : bone(b, part);
        }
    }
    return out;
}

// ---- the project's files ----

struct Project {
    fs::path root; // resolved
    fs::path art;  // resolved
};

bool inside(const fs::path& p, const fs::path& root) {
    const auto [r, q] = std::mismatch(root.begin(), root.end(), p.begin(), p.end());
    return r == root.end();
}

// A file the agent names: in the project whatever links it goes through, one of `extensions`, a plain file, not too big.
fs::path projectFile(const Project& project, const std::string& given, const std::vector<std::string>& extensions) {
    const fs::path asked{given};
    std::error_code ec;
    const fs::path full = fs::weakly_canonical(asked.is_absolute() ? asked : project.root / asked, ec);
    if (ec || (!inside(full, project.root) && !inside(full, project.art))) {
        bad(fmt::format("'{}' is not in the project", shortText(given, 120)), "name a file inside the project folder");
    }
    std::string ext = full.extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (std::ranges::find(extensions, ext) == extensions.end()) {
        bad(fmt::format("'{}' is not one of {}", full.filename().string(), fmt::join(extensions, ", ")),
            "bring another format to GLB first: the rigged-models skill has the helpers");
    }
    if (!fs::is_regular_file(full, ec)) {
        refuse(ToolErrorCode::NotFound, fmt::format("there is no file '{}' in the project", shortText(given, 120)));
    }
    if (const auto size = fs::file_size(full, ec); ec || size == 0 || size > kModelCap) {
        bad(fmt::format("'{}' is empty or over {} MB", full.filename().string(), kModelCap >> 20));
    }
    return full;
}

std::string inProject(const Project& project, const fs::path& p) {
    const fs::path rel = inside(p, project.art) ? fs::path("art") / p.lexically_relative(project.art) : p.lexically_relative(project.root);
    return rel.generic_string();
}

FolderHandle folderAt(const Project& project, const fs::path& below) {
    auto f = openArtFolder(project.art, below);
    if (!f) {
        refuse(ToolErrorCode::FailedPrecondition, f.error().message, "remove what is in its place under art/");
    }
    return std::move(*f);
}

// Whether `below` is there without making it. A link counts as there, and is refused when it is opened.
bool there(const Project& project, const fs::path& below) {
    std::error_code ec;
    return fs::symlink_status(project.art / below, ec).type() != fs::file_type::not_found && !ec;
}

json record(const FolderHandle& in, const std::string& file, std::size_t cap, const std::string& what) {
    bool over = false;
    const auto t = readRunFile(in, file, cap, over);
    json j = t && !over ? json::parse(*t, nullptr, false) : json();
    if (!j.is_object()) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("{} cannot be read{}", what, t ? "" : ": " + t.error().message));
    }
    return j;
}

void write(const FolderHandle& to, const std::string& file, const json& j) {
    if (auto w = keepText(to, file, j.dump(1, ' ', false, json::error_handler_t::replace) + "\n", ""); !w) {
        refuse(ToolErrorCode::Internal, fmt::format("{} could not be written: {}", file, w.error().message));
    }
}

std::string hashOf(const fs::path& file) {
    auto h = sha256File(file);
    if (!h) {
        refuse(ToolErrorCode::Internal, h.error().message);
    }
    return *h;
}

// A new folder for one run's files, held open, gone when the call ends unless it is kept under another name.
class RunFolder {
public:
    RunFolder(const Project& project, fs::path below) : project_(project), below_(std::move(below)), parent_(folderAt(project, below_)) {
        auto made = makeRunFolder(project.art / below_);
        if (!made) {
            refuse(ToolErrorCode::Internal, made.error().message);
        }
        made_ = std::move(*made);
    }
    RunFolder(const RunFolder&) = delete;
    RunFolder& operator=(const RunFolder&) = delete;
    ~RunFolder() {
        if (!kept_) {
            std::error_code ec;
            fs::remove_all(made_.path, ec); // removes a link, never what it points at
            // A folder made only for this, and left empty.
            for (fs::path p = below_; !p.empty(); p = p.parent_path()) {
                if (!fs::remove(project_.art / p, ec) || ec) {
                    break;
                }
            }
        }
    }
    [[nodiscard]] const fs::path& path() const { return made_.path; }
    [[nodiscard]] const FolderHandle& handle() const { return made_.handle; }
    // After a run: a file of the folder for a reader that opens it by its path. Fails when the run put something else in
    // the folder's place, on any part of the way.
    [[nodiscard]] fs::path file(const std::string& name) const {
        const FolderHandle now = folderAt(project_, below_ / made_.path.filename());
        struct stat a{};
        struct stat b{};
        if (::fstat(now.get(), &a) != 0 || ::fstat(made_.handle.get(), &b) != 0 || a.st_dev != b.st_dev || a.st_ino != b.st_ino) {
            refuse(ToolErrorCode::Internal, "the run changed the folder Studio made for it");
        }
        if (auto ok = checkRunFile(made_.path / name); !ok) {
            refuse(ToolErrorCode::Internal, fmt::format("the run left no usable {}: {}", name, ok.error().message));
        }
        return made_.path / name;
    }
    void keepAs(const std::string& name) {
        if (::renameat(parent_.get(), made_.path.filename().c_str(), parent_.get(), name.c_str()) != 0) {
            refuse(ToolErrorCode::Internal, fmt::format("the folder {} could not be made", name));
        }
        kept_ = true;
    }

private:
    const Project& project_;
    fs::path below_;
    FolderHandle parent_;
    NewRunFolder made_;
    bool kept_ = false;
};

// ---- running ----

json runJob(const CharacterRun& run, const std::string& job, json args, const RunFolder& folder, int seconds) {
    args["folder"] = folder.path().string();
    const api::CallResult r = run(job, args, seconds);
    if (!r.success) {
        ToolError e = r.error.value_or(ToolError{ToolErrorCode::Internal, "Blender did not answer", "", nullptr});
        // A Python error comes with the line of code it was on; what went wrong is after the error's kind, on the last lines. The scripts are
        // Studio's, so the advice for a script the caller wrote does not fit.
        std::string m = e.message;
        while (!m.empty() && std::isspace(static_cast<unsigned char>(m.back())) != 0) {
            m.pop_back();
        }
        if (e.code == ToolErrorCode::Internal) {
            bool said = false;
            for (const char* kind : {"\nValueError: ", "\nRuntimeError: "}) {
                if (const std::size_t at = m.rfind(kind); at != std::string::npos) {
                    m = m.substr(at + std::string_view(kind).size());
                    said = true;
                    break;
                }
            }
            e.recovery = said ? "change what the message is about and call it again"
                              : "try once more with a simpler request; if it stays, report the message as a fault of the tool";
            if (said) {
                e.code = ToolErrorCode::InvalidArguments;
            }
        }
        e.message = shortText(m, 1500);
        e.details = json{{"produced", json::array()}};
        throw Refusal{std::move(e)};
    }
    (void)folder.file("answer.json");
    return record(folder.handle(), "answer.json", kAnswerCap, "the run's answer");
}

// A name from a run or from a file under art/.
std::string nameIn(const json& v) {
    if (!v.is_string() || v.get<std::string>().empty() || v.get<std::string>().size() > 200) {
        throw std::runtime_error("a name is empty or too long");
    }
    return v.get<std::string>();
}
std::vector<std::string> namesIn(const json& v) {
    std::vector<std::string> out;
    if (!v.is_array() || v.size() > kMostNames) {
        throw std::runtime_error("a list of names is too long");
    }
    for (const json& n : v) {
        out.push_back(nameIn(n));
    }
    return out;
}
json rolesIn(const json& v) {
    json out{{"joints", json::object()}, {"spine", namesIn(v.at("spine"))}};
    for (const auto& [part, bone] : v.at("joints").items()) {
        if (std::ranges::find(kRoles, part) == kRoles.end()) {
            throw std::runtime_error("an unknown part");
        }
        out["joints"][part] = nameIn(bone);
    }
    return out;
}
double numberIn(const json& v, double lo, double hi) {
    const double x = v.get<double>();
    if (!(x >= lo && x <= hi)) {
        throw std::runtime_error("a number is out of range");
    }
    return x;
}

// ---- what is kept ----

struct Character {
    std::string name;
    fs::path model;
    std::string sha;
    json roles;
    std::vector<std::string> clips;
    std::vector<std::string> bones;
    std::vector<std::string> shapes; // the face's
    std::vector<std::string> skin;   // the meshes that are skin; empty: all of them
    float facing = 0.0f;
    float unit = 1.0f;
};

Character character(const Project& project, const std::string& name) {
    const fs::path below = fs::path("characters") / name;
    if (!there(project, below / "character.json")) {
        refuse(ToolErrorCode::NotFound, fmt::format("no character '{}' has been inspected", name), "character.inspect it first");
    }
    const json j = record(folderAt(project, below), "character.json", kRecordCap, fmt::format("the character '{}'", name));
    Character c;
    c.name = name;
    try {
        c.sha = nameIn(j.at("sha256"));
        c.roles = rolesIn(j.at("roles"));
        c.clips = namesIn(j.at("clips"));
        c.bones = namesIn(j.at("bones"));
        c.shapes = namesIn(j.value("shapes", json::array()));
        c.skin = namesIn(j.value("skin", json::array()));
        c.facing = static_cast<float>(numberIn(j.at("facing"), -360.0, 360.0));
        c.unit = static_cast<float>(numberIn(j.at("unit"), 1.0e-4, 1.0e4));
    } catch (const std::exception& e) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("the character '{}' cannot be read: {}", name, e.what()), "character.inspect it again");
    }
    c.model = projectFile(project, j.value("model", std::string{}), {".glb"});
    if (hashOf(c.model) != c.sha) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("the model of '{}' has changed since it was inspected", name), "character.inspect it again");
    }
    return c;
}

json characterJob(const Character& c) { return json{{"name", c.name}, {"model", c.model.string()}, {"roles", c.roles}, {"skin", c.skin}}; }

std::set<std::string> motionNames(const Project& project) {
    std::set<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(project.art / "motions", ec), end; !ec && it != end && out.size() < kMostMotions; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        if (plainAssetName(n) && there(project, fs::path("motions") / n / "motion.json")) {
            out.insert(n);
        }
    }
    return out;
}

// A motion as the take job takes it, and for the record what it is.
json motionJob(const Project& project, const std::string& name, json& credit) {
    const fs::path below = fs::path("motions") / name;
    const FolderHandle folder = folderAt(project, below);
    const json j = record(folder, "motion.json", kRecordCap, fmt::format("the motion '{}'", name));
    try {
        const std::string file = nameIn(j.at("file"));
        if (file != "source.glb" && file != "source.fbx" && file != "source.bvh") {
            throw std::runtime_error("its file is not a source file");
        }
        const fs::path full = projectFile(project, (project.art / below / file).string(), {".glb", ".fbx", ".bvh"});
        if (hashOf(full) != nameIn(j.at("sha256"))) {
            throw std::runtime_error("its file is not the one that was added");
        }
        credit.push_back(json{{"motion", name}, {"source", nameIn(j.at("source"))}, {"licence", nameIn(j.at("licence"))}, {"credit", nameIn(j.at("credit"))}});
        return json{{"file", full.string()}, {"clip", nameIn(j.at("clip"))}, {"roles", rolesIn(j.at("roles"))}, {"rate", numberIn(j.at("rate"), 1.0, 1000.0)}};
    } catch (const std::exception& e) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("the motion '{}' cannot be read: {}", name, e.what()), "add it again with motion.add, under another name");
    }
}

struct Take {
    int number = 0;
    fs::path below; // art/performances/<character>/<name>/take-NNN
    fs::path glb;
    MadeTake made;
    json spec;             // the performance
    std::string modelSha;
    json credit = json::array();
    json stage; // null for one made alone
};

int lastTake(const Project& project, const fs::path& below) {
    int last = 0;
    std::error_code ec;
    for (fs::directory_iterator it(project.art / below, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        if (n.size() == 8 && n.starts_with("take-") && std::ranges::all_of(n.substr(5), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            last = std::max(last, std::stoi(n.substr(5)));
        }
    }
    return last;
}

Take readTake(const Project& project, const std::string& who, const std::string& name, int number) {
    Take t;
    t.below = fs::path("performances") / who / name;
    t.number = number > 0 ? number : lastTake(project, t.below);
    t.below /= fmt::format("take-{:03d}", t.number);
    if (t.number == 0 || !there(project, t.below)) {
        refuse(ToolErrorCode::NotFound, fmt::format("there is no such take of '{}' by '{}'", name, who), "make one with performance.build");
    }
    const FolderHandle folder = folderAt(project, t.below);
    const json j = record(folder, "performance.json", kRecordCap, "the take");
    t.spec = j.value("performance", json::object());
    t.modelSha = j.value("modelSha256", std::string{});
    t.credit = j.value("credit", json::array());
    t.stage = j.value("stage", json());
    auto made = readMadeTake(record(folder, "made.json", kMadeCap, "what the take holds"));
    if (!made) {
        refuse(ToolErrorCode::FailedPrecondition, made.error().message, "make the take again");
    }
    t.made = std::move(*made);
    t.glb = project.art / t.below / "take.glb";
    if (auto ok = checkRunFile(t.glb); !ok) {
        refuse(ToolErrorCode::FailedPrecondition, ok.error().message, "make the take again");
    }
    return t;
}

int takeArgument(const json& args) {
    const double n = asked(args, "take", 1, kMostTakes, 0);
    if (n != std::floor(n)) {
        bad("`take` is not a whole number");
    }
    return static_cast<int>(n);
}

PerformanceReport measure(const fs::path& glb, const MadeTake& made, const json& spec) {
    Meant meant;
    for (const json& p : spec.value("poses", json::array())) {
        if (p.is_object() && p.value("strike", false)) {
            meant.strikes.push_back(p.value("at", 0.0));
        }
    }
    for (const json& l : spec.value("layers", json::array())) {
        if (l.is_object() && l.contains("tremble")) {
            meant.trembles.emplace_back(numberIn(l.at("tremble").at(0), 0.0, kPerformanceMaxSeconds), numberIn(l.at("tremble").at(1), 0.0, kPerformanceMaxSeconds));
        }
    }
    meant.loop = spec.value("loop", false);
    auto r = checkTake(glb, made, meant);
    if (!r) {
        refuse(ToolErrorCode::Internal, "the take cannot be read by the engine: " + r.error().message);
    }
    return std::move(*r);
}

json reportJson(const PerformanceReport& r) {
    json out = r.toJson();
    out["means"] = r.findings.empty() ? "nothing measured is broken. This does not say the acting is good: look at the pictures."
                                      : "each finding is something a viewer would see. Change the performance and build again.";
    return out;
}

void keepPicture(const Project& project, const RunFolder& folder, const std::string& file, const std::string& as) {
    (void)folder.file(file);
    if (auto k = keepRunFile(folder.handle(), file, folderAt(project, "preview"), as, ""); !k) {
        refuse(ToolErrorCode::Internal, "the picture could not be kept: " + k.error().message);
    }
}

api::CallResult answer(json value, std::string summary) {
    api::CallResult r;
    r.result = std::move(value);
    r.summary = std::move(summary);
    return r;
}

// ---- the tools ----

api::CallResult inspectCharacter(const json& args, const Project& project, const CharacterRun& run) {
    onlyKeys(args, {"model", "name", "roles", "skin"});
    const std::string name = plainName(args, "name");
    const fs::path model = projectFile(project, text(args, "model", 1000, true), {".glb"});
    const json roles = args.contains("roles") ? rolesArgument(args.at("roles")) : json::object();
    std::vector<std::string> skin;
    if (args.contains("skin")) {
        if (!args.at("skin").is_array() || args.at("skin").empty() || args.at("skin").size() > 40) {
            bad("`skin` is not a list of the model's meshes");
        }
        for (const json& s : args.at("skin")) {
            if (!s.is_string() || s.get<std::string>().empty() || s.get<std::string>().size() > 200) {
                bad("`skin` holds something that is not a mesh's name");
            }
            skin.push_back(s.get<std::string>());
        }
    }
    const RunFolder folder(project, fs::path("characters") / name);
    json got = runJob(run, "character", json{{"name", name}, {"model", model.string()}, {"roles", roles}, {"skin", skin}, {"picture", (folder.path() / "controls.png").string()}},
                      folder, 300);
    try {
        const std::vector<std::string> bones = namesIn(got.at("boneNames"));
        const std::vector<std::string> lacks = namesIn(got.at("lacks"));
        const json found = rolesIn(got.at("roles"));
        if (!lacks.empty()) {
            refuse(ToolErrorCode::FailedPrecondition,
                   fmt::format("the skeleton's {} could not be told from its bones", fmt::join(lacks, ", ")),
                   "name them with `roles`, or, when the model is not a two-legged body, animate it with the clip helpers instead",
                   json{{"boneNames", bones}, {"found", found}});
        }
        std::vector<std::string> clips;
        for (const json& c : got.at("clips")) {
            clips.push_back(nameIn(c.at("name")));
        }
        json keep{{"version", 1}, {"model", inProject(project, model)}, {"sha256", hashOf(model)}, {"roles", found}, {"clips", namesIn(json(clips))}, {"bones", bones}, {"shapes", namesIn(got.value("shapes", json::array()))}, {"skin", skin},
                  {"facing", numberIn(got.at("facing"), -360.0, 360.0)}, {"unit", numberIn(got.at("unit"), 1.0e-4, 1.0e4)}};
        const std::string picture = name + "_controls.png";
        keepPicture(project, folder, "controls.png", picture);
        write(folderAt(project, fs::path("characters") / name), "character.json", keep);
        got.erase("boneNames");
        got["picture"] = "art/preview/" + picture;
        got["pictureShows"] = "three poses from the front and the side: hanging arms; a bent spine with a fist on the hip and an arm up; a step with the "
                              "weight on the left foot, turned. Look for elbows and knees that bend the wrong way and for torn skin.";
    } catch (const std::exception& e) {
        refuse(ToolErrorCode::Internal, fmt::format("the run's answer makes no sense: {}", e.what()));
    }
    return answer(std::move(got), fmt::format("'{}' can perform", name));
}

api::CallResult addMotion(const json& args, const Project& project, const CharacterRun& run) {
    onlyKeys(args, {"file", "clip", "name", "source", "licence", "credit", "character", "roles"});
    const std::string name = plainName(args, "name");
    for (const char* key : {"source", "licence", "credit"}) {
        if (!args.contains(key)) {
            bad(fmt::format("the motion has no `{}`", key),
                "say where it came from, under which licence and who to credit; without a licence that allows it, a motion may not be used");
        }
    }
    const std::string source = text(args, "source", 200, true);
    const std::string licence = text(args, "licence", 200, true);
    const std::string credit = text(args, "credit", 200, true);
    const std::string clip = text(args, "clip", 200, false);
    const fs::path file = projectFile(project, text(args, "file", 1000, true), {".glb", ".fbx", ".bvh"});
    const json roles = args.contains("roles") ? rolesArgument(args.at("roles")) : json::object();
    const fs::path below = fs::path("motions") / name;
    if (there(project, below)) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("there is a motion '{}' already", name), "give this one another name");
    }
    std::string ext = file.extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    json job{{"file", file.string()}, {"clip", clip}, {"roles", roles}};
    json got;
    {
        const RunFolder folder(project, "preview");
        if (args.contains("character")) {
            job["character"] = characterJob(character(project, plainName(args, "character")));
            job["picture"] = (folder.path() / "motion.png").string();
        }
        got = runJob(run, "motion", job, folder, 600);
        try {
            const std::vector<std::string> bones = namesIn(got.at("boneNames"));
            const std::vector<std::string> lacks = namesIn(got.at("lacks"));
            if (!lacks.empty()) {
                refuse(ToolErrorCode::FailedPrecondition, fmt::format("the motion's {} could not be told from its bones", fmt::join(lacks, ", ")),
                       "name them with `roles`", json{{"boneNames", bones}, {"found", rolesIn(got.at("roles"))}});
            }
        } catch (const std::exception& e) {
            refuse(ToolErrorCode::Internal, fmt::format("the run's answer makes no sense: {}", e.what()));
        }
        if (job.contains("picture")) {
            keepPicture(project, folder, "motion.png", name + "_motion.png");
            got["picture"] = "art/preview/" + name + "_motion.png";
        }
    }
    try {
        json keep{{"version", 1}, {"file", "source" + ext}, {"clip", nameIn(got.at("clip"))}, {"roles", rolesIn(got.at("roles"))},
                  {"rate", numberIn(got.at("rate"), 1.0, 1000.0)}, {"seconds", numberIn(got.at("seconds"), 0.0, 1.0e5)},
                  {"source", source}, {"licence", licence}, {"credit", credit}, {"from", inProject(project, file)}, {"sha256", hashOf(file)}};
        const FolderHandle to = folderAt(project, below);
        auto from = openRunFolder(file.parent_path());
        const Result<void> kept = from ? keepRunFile(*from, file.filename().string(), to, "source" + ext, "") : Result<void>(std::unexpected(from.error()));
        if (!kept) {
            refuse(ToolErrorCode::Internal, "the file could not be copied: " + kept.error().message);
        }
        write(to, "motion.json", keep);
    } catch (const std::exception& e) {
        refuse(ToolErrorCode::Internal, fmt::format("the run's answer makes no sense: {}", e.what()));
    }
    got.erase("boneNames");
    got.erase("roles");
    got["name"] = name;
    return answer(std::move(got), fmt::format("added the motion '{}'", name));
}

// A take on a shared stage (ADR-3285): who else was in it and what their hands did. Kept in each of the takes.
// Its record: `place` by character (at [x, z], heading, scale) and `meets` by name (from, to, hands [[who, side], [who, side]]).

// Where a take's character stands, and one of its hands.
Palm palmOf(const Take& take, const Character& who, const std::string& side, const json& place) {
    Palm p;
    p.glb = take.glb;
    p.made = &take.made;
    for (const auto& [part, bone] : who.roles.at("joints").items()) {
        if (!part.ends_with("." + side)) {
            continue;
        }
        const std::string limb = part.substr(0, part.size() - 2);
        if (limb == "hand") {
            p.joint = bone.get<std::string>();
            p.joints.push_back(p.joint);
        } else if (std::isdigit(static_cast<unsigned char>(limb.back())) != 0) { // index2
            p.joints.push_back(bone.get<std::string>());
        }
    }
    p.skin = who.skin;
    p.at = glm::vec2(static_cast<float>(numberIn(place.at("at").at(0), -1.0e5, 1.0e5)), static_cast<float>(numberIn(place.at("at").at(1), -1.0e5, 1.0e5)));
    p.turn = static_cast<float>(numberIn(place.at("heading"), -720.0, 720.0)) - take.made.facing;
    p.scale = static_cast<float>(numberIn(place.at("scale"), 1.0e-4, 1.0e4));
    return p;
}

// The arms, and what of the body they could go into.
// How deep a hand may be in a leg, metres: a hand that lies there is about 5 mm in, one that goes through is as deep as a hand is thick (ADR-3441).
constexpr float kLegGives = 0.025f;
constexpr float kSleeve = 1.6f; // a forearm has a sleeve on

std::pair<std::vector<BodyPart>, std::vector<BodyPart>> bodyOf(const Character& who) {
    std::map<std::string, BodyPart> arms;
    std::map<std::string, BodyPart> body;
    const auto put = [](std::map<std::string, BodyPart>& to, const std::string& name, const json& bone, bool first) {
        BodyPart& p = to[name];
        p.name = name;
        p.joints.insert(first ? p.joints.begin() : p.joints.end(), bone.get<std::string>());
    };
    for (const auto& [part, bone] : who.roles.at("joints").items()) {
        const bool sided = part.ends_with(".L") || part.ends_with(".R");
        const std::string limb = sided ? part.substr(0, part.size() - 2) : part;
        const std::string side = part.ends_with(".L") ? "left" : "right";
        if (limb == "hand" || std::isdigit(static_cast<unsigned char>(limb.back())) != 0) {
            put(arms, fmt::format("the {} hand", side), bone, limb == "hand");
        } else if (limb == "forearm") {
            put(arms, fmt::format("the {} forearm", side), bone, true);
            arms.at(fmt::format("the {} forearm", side)).sleeve = kSleeve;
        } else if (limb == "thigh" || limb == "shin") {
            put(body, fmt::format("the {} leg", side), bone, limb == "thigh");
            body.at(fmt::format("the {} leg", side)).gives = kLegGives;
        } else if (limb == "head") {
            put(body, "the head", bone, true);
        } else if (limb == "hips") {
            put(body, "the trunk", bone, true);
        }
    }
    for (const json& bone : who.roles.at("spine")) {
        put(body, "the trunk", bone, false);
    }
    std::pair<std::vector<BodyPart>, std::vector<BodyPart>> out;
    for (auto& [name, p] : arms) {
        out.first.push_back(std::move(p));
    }
    for (auto& [name, p] : body) {
        out.second.push_back(std::move(p));
    }
    return out;
}

std::vector<HandAndLeg> handsAndLegs(const Character& who) {
    const json& joints = who.roles.at("joints");
    std::vector<HandAndLeg> out;
    for (const std::string side : {"L", "R"}) {
        const auto of = [&](const std::string& part, const std::string& s) { return joints.value(part + "." + s, std::string{}); };
        const std::string name = side == "L" ? "the left" : "the right";
        HandAndLeg one{{name + " hand", {of("hand", side)}}, {name + " leg", {of("thigh", side)}}, of("shin", side), of("thigh", side == "L" ? "R" : "L"), side == "L"};
        for (const auto& [part, bone] : joints.items()) {
            if (part.ends_with("." + side) && part.size() > 2 && std::isdigit(static_cast<unsigned char>(part[part.size() - 3])) != 0) { // index2.L
                one.hand.joints.push_back(bone.get<std::string>());
            }
        }
        out.push_back(std::move(one));
    }
    return out;
}

std::vector<ArmJoints> armsOf(const Character& who) {
    const json& joints = who.roles.at("joints");
    const json& spine = who.roles.at("spine");
    const std::string chest = spine.empty() ? joints.value("hips", std::string{}) : spine.back().get<std::string>();
    std::vector<ArmJoints> out;
    for (const std::string side : {"L", "R"}) {
        const auto of = [&](const std::string& part) { return joints.value(part + "." + side, std::string{}); };
        const std::string middle = of("middle1");
        out.push_back({side, of("upperarm"), of("forearm"), of("hand"), of("index1"), middle.empty() ? of("index1") : middle, of("pinky1"), chest});
    }
    return out;
}

StageBox boxOf(const json& t) {
    const auto n = [](const json& v) { return static_cast<float>(numberIn(v, -1.0e5, 1.0e5)); };
    StageBox box{.at = {n(t.at("at").at(0)), n(t.at("at").at(1))}, .size = {n(t.at("size").at(0)), n(t.at("size").at(1)), n(t.at("size").at(2))}, .up = n(t.at("up")),
                 .turn = n(t.at("heading"))};
    if (t.contains("gives")) {
        const json& g = t.at("gives");
        box.gives = {n(g.at("by").at(0)), n(g.at("by").at(1)), n(g.at("by").at(2))};
        box.givesFrom = numberIn(g.at("from"), 0.0, kPerformanceMaxSeconds);
        box.givesTo = numberIn(g.at("to"), 0.0, kPerformanceMaxSeconds);
    }
    return box;
}

struct Measured {
    PerformanceReport report;
    json contacts = json::array(); // each meeting this take is in: who, joints, points
};

// From when to when a performance asks for a body that has no part in what its hands do (`"body": 0`, ADR-3387).
std::vector<std::pair<double, double>> stillOnPurpose(const json& spec) {
    std::vector<std::pair<double, double>> out;
    const double all = spec.value("style", json::object()).value("body", 1.0);
    double before = 0.0;
    for (const json& p : spec.value("poses", json::array())) {
        const double at = p.at("at").get<double>();
        if (p.value("body", all) <= 0.0) {
            out.emplace_back(before, at);
        }
        before = at;
    }
    return out;
}

// From when to when a hand is asked for that does not lie flat: said so, closed to a fist, or on the hip (ADR-3422).
std::vector<std::pair<double, double>> notFlat(const json& spec, const std::string& side) {
    std::vector<std::pair<double, double>> out;
    constexpr double kFist = 0.45; // as FIST in lying.py
    double curl = 0.0;
    json hand = json::object();
    bool was = false;
    for (const json& p : spec.value("poses", json::array())) {
        const double at = p.at("at").get<double>();
        if (const auto c = p.find("curl"); c != p.end()) {
            curl = c->is_object() ? c->value(side, curl) : c->get<double>();
        }
        if (const json hands = p.value("hands", json::object()); hands.contains(side)) {
            hand = hands.at(side);
        }
        const bool now = !hand.value("flat", true) || curl > kFist || hand.value("on", std::string{}) == "hip";
        if (now && !was) {
            out.emplace_back(at - p.value("takes", 0.7), kPerformanceMaxSeconds);
        } else if (!now && was) {
            out.back().second = at;
        }
        was = now;
    }
    return out;
}

std::vector<HandAtRest> handsAtRest(const Character& who, const json& spec) {
    std::vector<HandAtRest> out;
    for (const ArmJoints& arm : armsOf(who)) {
        HandAtRest one{.side = arm.side, .hand = {arm.side == "L" ? "the left hand" : "the right hand", {arm.hand}}, .thumb = {}, .index = arm.index, .middle = arm.middle,
                       .pinky = arm.pinky, .meant = notFlat(spec, arm.side)};
        for (const auto& [part, bone] : who.roles.at("joints").items()) {
            if (part.ends_with("." + arm.side) && part.size() > 2 && std::isdigit(static_cast<unsigned char>(part[part.size() - 3])) != 0) {
                (part.starts_with("thumb") ? one.thumb : one.hand.joints).push_back(bone.get<std::string>());
            }
        }
        out.push_back(std::move(one));
    }
    return out;
}

// The take alone, and against the others of its stage.
Measured measureTake(const Project& project, const Take& take, const std::string& who, const std::string& name) {
    Measured out;
    out.report = measure(take.glb, take.made, take.spec);
    const Character body = character(project, who);
    const auto [arms, rest] = bodyOf(body);
    std::vector<std::string> known;
    for (const json& bone : body.roles.at("joints")) {
        known.push_back(bone.get<std::string>());
    }
    for (const json& bone : body.roles.at("spine")) {
        known.push_back(bone.get<std::string>());
    }
    if (const auto inside = measureInside(take.glb, take.made, body.skin, arms, rest, known)) {
        findInside(out.report, take.made, *inside);
    } else {
        out.report.notes.push_back(fmt::format("whether the arms go into the body cannot be measured: {}", inside.error().message));
    }
    if (const auto behind = measureBehind(take.glb, take.made, body.skin, handsAndLegs(body), known)) {
        findBehind(out.report, *behind);
    } else {
        out.report.notes.push_back(fmt::format("whether a hand hangs behind a leg cannot be measured: {}", behind.error().message));
    }
    if (const auto moves = measureArms(take.glb, take.made, armsOf(body))) {
        findArms(out.report, take.made, *moves);
    } else {
        out.report.notes.push_back(fmt::format("how the arms turn cannot be measured: {}", moves.error().message));
    }
    const json& joints = body.roles.at("joints");
    const json& spine = body.roles.at("spine");
    if (const std::string head = joints.value("head", std::string{}); !head.empty() && !spine.empty()) {
        if (const auto held = findHead(out.report, take.glb, take.made, head, spine.back().get<std::string>()); !held) {
            out.report.notes.push_back(fmt::format("how the head moves cannot be measured: {}", held.error().message));
        }
    }
    if (const TrunkJoints trunk{joints.value("hips", std::string{}), spine.empty() ? std::string{} : spine.back().get<std::string>(), joints.value("head", std::string{})};
        !trunk.hips.empty() && !trunk.chest.empty() && !trunk.head.empty()) {
        std::vector<BodyPart> hands;
        for (const auto& [part, called] : {std::pair{"hand.L", "the left hand"}, std::pair{"hand.R", "the right hand"}}) {
            if (const std::string hand = joints.value(part, std::string{}); !hand.empty()) {
                hands.push_back({called, {hand}});
            }
        }
        if (const auto held = findStillBody(out.report, take.glb, take.made, hands, trunk, stillOnPurpose(take.spec)); !held) {
            out.report.notes.push_back(fmt::format("whether the body has a part in what the hands do cannot be measured: {}", held.error().message));
        }
    }
    const json things = take.stage.is_object() ? take.stage.value("things", json::object()) : json::object();
    {
        const std::vector<HandAtRest> hands = handsAtRest(body, take.spec);
        std::vector<RestLeg> legs;
        for (const HandAndLeg& leg : handsAndLegs(body)) {
            legs.push_back({leg.thigh, leg.knee, leg.left ? "L" : "R"});
        }
        std::vector<std::pair<std::string, StageBox>> boxes;
        for (const auto& [thing, box] : things.items()) {
            boxes.emplace_back(thing, boxOf(box));
        }
        const json alone{{"at", json::array({0.0, 0.0})}, {"heading", take.made.facing}, {"scale", 1.0}};
        Palm stands = palmOf(take, body, "L", take.stage.is_object() ? take.stage.at("place").at(who) : alone);
        stands.known = known;
        if (const auto rests = measureRests(stands, hands, legs, boxes)) {
            findRests(out.report, take.made, *rests);
        } else {
            out.report.notes.push_back(fmt::format("how the hands rest cannot be measured: {}", rests.error().message));
        }
        if (const auto early = findEarlyHands(out.report, take.glb, take.made, hands, legs); !early) {
            out.report.notes.push_back(fmt::format("whether a hand holds the body as it sits down cannot be measured: {}", early.error().message));
        }
    }
    if (!take.stage.is_object()) {
        return out;
    }
    json through = json::object();
    for (const auto& [thing, box] : things.items()) { // a body leaning on a wall is not to be in it
        constexpr float kThrough = 0.01f;
        const auto deep = measureThrough(palmOf(take, character(project, who), "L", take.stage.at("place").at(who)), boxOf(box));
        if (!deep) {
            out.report.findings.push_back({"through", fmt::format("whether the body goes into '{}' cannot be measured: {}", thing, deep.error().message), 0.0, {}});
            continue;
        }
        through[thing] = std::round(deep->inside * 1000.0f);
        if (deep->inside > kThrough) {
            out.report.findings.push_back({"through", fmt::format("the body goes {:.0f} mm into '{}'", deep->inside * 1000.0f, thing), deep->at, {}});
        }
    }
    if (!through.empty()) {
        out.report.measured["throughMm"] = std::move(through);
    }
    if (!take.stage.contains("meets") || take.stage.at("meets").empty()) {
        return out;
    }
    const auto say = [&](std::string what, double at) { out.report.findings.push_back({"meet", std::move(what), at, {}}); };
    json seen = json::array();
    for (const auto& [meeting, m] : take.stage.at("meets").items()) {
        const double from = numberIn(m.at("from"), 0.0, kPerformanceMaxSeconds);
        const double to = numberIn(m.at("to"), 0.0, kPerformanceMaxSeconds);
        const std::array<std::string, 2> whose{nameIn(m.at("hands").at(0).at(0)), nameIn(m.at("hands").at(1).at(0))};
        if (whose[0] != who && whose[1] != who) {
            continue;
        }
        const std::string& other = whose[0] == who ? whose[1] : whose[0];
        if (!plainAssetName(other)) {
            refuse(ToolErrorCode::FailedPrecondition, "the take's record names nobody", "build it again");
        }
        const Character me = character(project, who);
        const bool thing = things.contains(other);
        std::array<Palm, 2> palms;
        std::optional<Take> theirs;
        if (thing) {
            palms[0] = palmOf(take, me, nameIn(m.at("hands").at(0).at(1)), take.stage.at("place").at(who));
        } else {
            theirs = readTake(project, other, name, take.number); // the same number: they were made together
            const Character they = character(project, other);
            for (std::size_t k = 0; k < 2; ++k) {
                const bool mine = whose[k] == who;
                palms[k] = palmOf(mine ? take : *theirs, mine ? me : they, nameIn(m.at("hands").at(k).at(1)), take.stage.at("place").at(whose[k]));
            }
        }
        const auto met = thing ? measurePalm(palms[0], boxOf(things.at(other)), from, to) : measurePalms(palms[0], palms[1], from, to);
        if (!met) {
            say(fmt::format("the meeting '{}' cannot be measured: {}", meeting, met.error().message), from);
            continue;
        }
        const float reach = palmReach(met->height);
        const PalmMeeting::Moment* worst = &met->moments.front();
        for (const PalmMeeting::Moment& x : met->moments) {
            if (std::max(x.apart, x.inside) > std::max(worst->apart, worst->inside)) {
                worst = &x;
            }
        }
        if (std::max(worst->apart, worst->inside) > reach) {
            const std::string side = thing ? fmt::format("'{}'", other) : std::string("the other");
            say(worst->inside > worst->apart
                    ? fmt::format("in '{}' one hand is {:.0f} mm inside {} at {:.2f} s", meeting, worst->inside * 1000.0f, side, worst->at)
                    : fmt::format("in '{}' the hand is {:.0f} mm apart from {} at {:.2f} s: it cannot get there, bring the two closer or move the point",
                                  meeting, worst->apart * 1000.0f, side, worst->at),
                worst->at);
        }
        const auto slid = std::ranges::max_element(met->moments, {}, &PalmMeeting::Moment::moved);
        const bool pushed = m.contains("push");
        if (thing && !pushed && slid->moved > reach) {
            say(fmt::format("in '{}' the hand slides {:.0f} mm on '{}' while it should lie still", meeting, slid->moved * 1000.0f, other), slid->at);
        }
        json moments = json::array();
        for (const PalmMeeting::Moment& x : met->moments) {
            moments.push_back({{"at", std::round(x.at * 1000.0) / 1000.0}, {"apartMm", std::round(x.apart * 10000.0f) / 10.0f}, {"insideMm", std::round(x.inside * 10000.0f) / 10.0f}});
        }
        seen.push_back({{"meet", meeting}, {"with", other}, {"allowedMm", std::round(reach * 10000.0f) / 10.0f}, {"moments", std::move(moments)}});
        const auto point = [](const glm::vec3& v) { return json::array({v.x, v.y, v.z}); };
        if (thing) {
            seen.back()["movedMm"] = std::round(slid->moved * 10000.0f) / 10.0f;
            out.contacts.push_back({{"from", from}, {"to", to}, {"thing", other}, {"joint", palms[0].joint}, {"point", point(met->first)}}); // ADR-3250
            continue;
        }
        out.contacts.push_back({{"from", from}, {"to", to}, {"first", whose[0]}, {"second", whose[1]}, {"joint", palms[0].joint}, {"point", point(met->first)},
                                {"otherJoint", palms[1].joint}, {"otherPoint", point(met->second)}});
    }
    out.report.measured["meets"] = std::move(seen);
    return out;
}

struct Published {
    std::string asset;
    std::map<std::string, int> takes; // by performance
};

Published published(const Project& project, const std::string& who) {
    Published p;
    const fs::path below = fs::path("performances") / who;
    if (!there(project, below / "published.json")) {
        return p;
    }
    const json j = record(folderAt(project, below), "published.json", kRecordCap, "what is published");
    try {
        p.asset = j.at("asset").get<std::string>();
        if (!plainAssetName(p.asset) || j.at("takes").size() > kMostPublished) {
            throw std::runtime_error("a name is not a plain name");
        }
        for (const auto& [n, t] : j.at("takes").items()) {
            if (!plainAssetName(n)) {
                throw std::runtime_error("a name is not a plain name");
            }
            p.takes[n] = static_cast<int>(numberIn(t, 1, kMostTakes));
        }
    } catch (const std::exception& e) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("what is published for '{}' cannot be read: {}", who, e.what()));
    }
    return p;
}

// Which way a performance is made (ADR-3387). The tool gets better, and a published take was looked at and approved as it was: built again, it is made the
// way it was then. A take says in its record which way it was made; one that does not is of the first.
constexpr int kWay = 2;
int wayOf(const Project& project, const std::string& who, const std::string& name, const json& performance) {
    const auto says = [](const json& part) { return part.contains("body"); }; // a word of the new way asks for the new way
    if (says(performance.value("style", json::object())) || std::ranges::any_of(performance.value("poses", json::array()), says)) {
        return kWay;
    }
    const Published p = published(project, who);
    const auto it = p.takes.find(name);
    if (it == p.takes.end()) {
        return kWay;
    }
    const std::string folder = fmt::format("take-{:03d}", it->second);
    const json was = record(folderAt(project, fs::path("performances") / who / name / folder), "performance.json", kRecordCap, "what the take is");
    return was.contains("way") ? static_cast<int>(numberIn(was.at("way"), 1, kWay)) : 1;
}

// One character, or several on one clock and one stage. Each of them gets its own take, all with the same number.
api::CallResult build(const json& args, const Project& project, const CharacterRun& run) {
    onlyKeys(args, {"character", "name", "performance", "cast", "place", "meets", "things"});
    const std::string name = plainName(args, "name");
    const bool together = args.contains("cast");
    std::vector<std::pair<Character, json>> cast; // with the performance as it was given
    if (together) {
        if (args.contains("character") || args.contains("performance")) {
            bad("give either `character` and `performance`, or `cast` with a performance for each");
        }
        const json& given = args.at("cast");
        if (!given.is_object() || given.size() < (args.contains("things") ? 1U : 2U) || given.size() > 4) {
            bad("`cast` is not an object with a performance for each of 2 to 4 characters, by name (or 1, with `things`)");
        }
        for (const auto& [who, performance] : given.items()) {
            if (!plainAssetName(who)) {
                bad("`cast` has a character with no plain name");
            }
            cast.emplace_back(character(project, who), performance);
        }
    } else {
        if (args.contains("place") || args.contains("meets") || args.contains("things")) {
            bad("`place`, `meets` and `things` are for a `cast`");
        }
        cast.emplace_back(character(project, plainName(args, "character")), args.value("performance", json()));
    }
    std::set<std::string> names;
    double shortest = kPerformanceMaxSeconds;
    for (const auto& [who, performance] : cast) {
        names.insert(who.name);
        if (std::ranges::find(who.clips, name) != who.clips.end()) {
            bad(fmt::format("the character came with a clip '{}'", name), "give the performance another name");
        }
        if (performance.is_object() && performance.contains("seconds") && performance.at("seconds").is_number()) {
            shortest = std::min(shortest, performance.at("seconds").get<double>());
        }
    }
    std::vector<std::string> problems;
    CheckedStage stage;
    if (together) {
        stage = checkStage(args.value("place", json()), args.value("meets", json()), args.value("things", json()), names, shortest);
        problems = stage.problems;
    } else {
        stage.place[cast.front().first.name] = json{{"at", json::array({0.0, 0.0})}, {"heading", 0.0}, {"scale", 1.0}};
    }
    std::vector<CheckedPerformance> checked;
    for (const auto& [who, performance] : cast) {
        PerformanceRules rules;
        rules.motions = motionNames(project);
        rules.ownClips = {who.clips.begin(), who.clips.end()};
        rules.bones = {who.bones.begin(), who.bones.end()};
        rules.shapes = {who.shapes.begin(), who.shapes.end()};
        rules.others = names;
        rules.others.erase(who.name);
        if (problems.empty()) {
            for (const auto& [meeting, m] : stage.meets.items()) {
                for (const json& hand : m.at("hands")) {
                    if (hand.at(0) == who.name) {
                        rules.meets[hand.at(1).get<std::string>()][meeting] = {m.at("from").get<double>(), m.at("to").get<double>()};
                    }
                }
            }
        }
        checked.push_back(checkPerformance(performance, rules));
        for (const std::string& p : checked.back().problems) {
            problems.push_back(together ? who.name + ": " + p : p);
        }
    }
    if (!problems.empty()) {
        refuse(ToolErrorCode::InvalidArguments, fmt::format("the performance is not right: {}", fmt::join(problems, "; ")),
               "the character-performance skill has every field", json{{"problems", problems}});
    }
    int number = 1;
    for (const auto& [who, unused] : cast) {
        number = std::max(number, lastTake(project, fs::path("performances") / who.name / name) + 1);
    }
    if (number > kMostTakes) {
        refuse(ToolErrorCode::FailedPrecondition, "there are too many takes of this performance", "give it another name");
    }
    std::vector<std::unique_ptr<RunFolder>> folders;
    std::vector<json> credits;
    std::vector<int> ways;
    json jobs = json::array();
    for (std::size_t i = 0; i < cast.size(); ++i) {
        const Character& who = cast[i].first;
        json motions = json::object();
        json credit = json::array();
        for (const std::string& c : checked[i].clips) {
            motions[c] = c.starts_with("own:") ? json{{"own", true}, {"clip", c.substr(4)}} : motionJob(project, c, credit);
        }
        credits.push_back(std::move(credit));
        ways.push_back(wayOf(project, who.name, name, checked[i].value));
        folders.push_back(std::make_unique<RunFolder>(project, fs::path("performances") / who.name / name));
        json one{{"character", who.name}, {"model", who.model.string()}, {"roles", who.roles}, {"skin", who.skin}, {"performance", checked[i].value},
                 {"motions", motions}, {"name", name}, {"folder", folders.back()->path().string()}, {"way", ways[i]}};
        one.update(stage.place.at(who.name));
        jobs.push_back(std::move(one));
    }
    const json got = runJob(run, "take", json{{"cast", jobs}, {"meets", stage.meets}, {"things", stage.things}}, *folders.front(), together ? 1800 : 900);
    const std::string take = fmt::format("take-{:03d}", number);
    for (std::size_t i = 0; i < cast.size(); ++i) {
        const Character& who = cast[i].first;
        const RunFolder& folder = *folders[i];
        (void)folder.file("made.json");
        const auto made = readMadeTake(record(folder.handle(), "made.json", kMadeCap, "what the run made"));
        if (!made) {
            refuse(ToolErrorCode::Internal, made.error().message);
        }
        if (made->clip != name) {
            refuse(ToolErrorCode::Internal, "the run made another clip than it was asked for");
        }
        (void)measure(folder.file("take.glb"), *made, checked[i].value); // the engine can read it, before anything is kept
        json keep{{"version", 1}, {"character", who.name}, {"name", name}, {"modelSha256", who.sha}, {"performance", checked[i].value}, {"credit", credits[i]}, {"way", ways[i]}};
        if (together) {
            keep["stage"] = json{{"place", stage.place}, {"meets", stage.meets}, {"things", stage.things}};
        }
        write(folder.handle(), "performance.json", keep);
        (void)folder.file("performance.json");
    }
    for (const auto& folder : folders) {
        folder->keepAs(take);
    }
    json takes = json::array();
    std::size_t open = 0;
    for (const auto& [who, unused] : cast) {
        const Measured m = measureTake(project, readTake(project, who.name, name, number), who.name, name);
        open += m.report.findings.size();
        json one{{"character", who.name}, {"name", name}, {"take", number}, {"folder", "art/" + (fs::path("performances") / who.name / name / take).generic_string()},
                 {"check", reportJson(m.report)}};
        if (ways[takes.size()] < kWay) {
            one["madeAsBefore"] = "the published take was made before the tool changed how hands move: this one is built as that was, so it keeps its look. Under another name, or "
                                  "with \"body\": 1 in its `style`, it is built the new way";
        }
        if (const json about = got.value("cast", json::object()).value(who.name, json::object()); about.is_object()) {
            for (const char* k : {"seconds", "lowered", "travels"}) {
                if (about.contains(k) && about.at(k).is_number()) {
                    one[k] = about.at(k);
                }
            }
        }
        takes.push_back(std::move(one));
    }
    json out = together ? json{{"name", name}, {"take", number}, {"takes", takes}} : takes.front();
    out["next"] = together ? "look at it with performance.look: with one of the characters alone, or with `together` for all of them" : "look at it with performance.look";
    return answer(std::move(out), open == 0 ? fmt::format("take {} of '{}': nothing measured is broken", number, name)
                                            : fmt::format("take {} of '{}': {} to mend", number, name, open));
}

// The seconds to draw: every pose once its hands have come to rest, which is a little after the body has. For the outline also the middle of every
// long stretch, so that a hold or a slow change is seen.
std::vector<double> momentsOf(const json& spec, double from, double to, bool between) {
    constexpr double kHandsRest = 0.12;
    constexpr std::size_t kMost = 24;
    std::vector<double> at;
    for (const json& p : spec.value("poses", json::array())) {
        if (p.is_object() && p.contains("at") && p.at("at").is_number()) {
            at.push_back(p.at("at").get<double>());
        }
    }
    std::vector<double> out;
    const auto add = [&](double t) {
        if (t >= from && t <= to && out.size() < kMost && (out.empty() || t > out.back() + 1.0e-3)) {
            out.push_back(t);
        }
    };
    for (std::size_t i = 0; i < at.size(); ++i) {
        const double next = i + 1 < at.size() ? at[i + 1] : to;
        add(std::min(at[i] + (i == 0 ? 0.0 : kHandsRest), std::max(at[i], next - 0.05)));
        if (between && next - at[i] > 1.2) {
            add(0.5 * (at[i] + next));
        }
    }
    return out;
}

api::CallResult look(const json& args, const Project& project, const CharacterRun& run) {
    onlyKeys(args, {"character", "name", "take", "kind", "angle", "from", "to", "every", "together"});
    const std::string who = plainName(args, "character");
    const std::string name = plainName(args, "name");
    const Take take = readTake(project, who, name, takeArgument(args));
    const std::string kind = args.contains("kind") ? text(args, "kind", 20, true) : "poses";
    if (kind != "poses" && kind != "motion" && kind != "outline" && kind != "sequence" && kind != "film") {
        bad("`kind` is not poses, motion, outline, sequence or film");
    }
    const double from = asked(args, "from", 0.0, take.made.seconds, 0.0);
    const double to = asked(args, "to", 0.0, take.made.seconds, take.made.seconds);
    if (to <= from) {
        bad("`to` is not after `from`");
    }
    json path = json::array();
    for (const MadeTake::PathPoint& p : take.made.path) {
        path.push_back(json::array({p.time, p.at.x, p.at.y, p.turn}));
    }
    const std::string ext = kind == "film" ? ".mp4" : ".png";
    json job{{"path", path}, {"kind", kind}, {"from", from}, {"to", to}, {"facing", take.made.facing}, {"angle", asked(args, "angle", -180.0, 180.0, 30.0)},
             {"count", kind == "outline" ? 8 : 16}, {"take", take.glb.string()}};
    const json things = take.stage.is_object() ? take.stage.value("things", json::object()) : json::object();
    const bool all = !things.empty() || (args.contains("together") && args.at("together").is_boolean() && args.at("together").get<bool>());
    if (all) {
        if (!take.stage.is_object()) {
            bad("this take was made alone", "leave `together` out");
        }
        json cast = json::array();
        for (const auto& [other, place] : take.stage.at("place").items()) {
            if (!plainAssetName(other)) {
                refuse(ToolErrorCode::FailedPrecondition, "the take's record names nobody", "build it again");
            }
            const Take one = readTake(project, other, name, take.number);
            json steps = json::array();
            for (const MadeTake::PathPoint& p : one.made.path) {
                steps.push_back(json::array({p.time, p.at.x, p.at.y, p.turn}));
            }
            cast.push_back({{"take", one.glb.string()}, {"path", steps}, {"at", place.at("at")},
                            {"turn", numberIn(place.at("heading"), -720.0, 720.0) - one.made.facing}, {"scale", numberIn(place.at("scale"), 1.0e-4, 1.0e4)}});
        }
        job["cast"] = cast;
        job["things"] = things;
        job["facing"] = 0.0; // the stage's own front
        job["path"] = json::array();
    }
    if (kind == "poses" || kind == "outline") {
        const std::vector<double> times = momentsOf(take.spec, from, to, kind == "outline");
        if (times.size() > 1) {
            job["times"] = times;
        }
    }
    std::optional<double> next; // a sequence goes on in another picture
    if (kind == "sequence") {
        // The timing itself, as black shapes: a shake, a hesitation or a sudden stop is not in any single pose.
        const double every = asked(args, "every", 0.033, 1.0, 0.125);
        constexpr std::size_t kCells = 32;
        json times = json::array();
        for (double t = from; t <= to + 1.0e-6; t = from + (every * static_cast<double>(times.size()))) {
            if (times.size() == kCells) {
                next = t;
                break;
            }
            times.push_back(t);
        }
        job["times"] = times;
        job["columns"] = 8;
    }
    const RunFolder folder(project, "preview");
    job["picture"] = (folder.path() / ("look" + ext)).string();
    json got = runJob(run, "look", job, folder, kind == "film" ? 1200 : 600);
    // Another angle is another picture, so two can be compared.
    const double angle = job.at("angle").get<double>();
    const std::string side = args.contains("angle") ? fmt::format("_{:.0f}deg", angle) : std::string();
    const std::string file = fmt::format("{}_{}_take{:03d}_{}{}{}{}", all ? "together" : who, name, take.number, kind,
                                         kind == "sequence" && from > 0.0 ? fmt::format("_from{:.0f}ms", from * 1000.0) : std::string(), side, ext);
    keepPicture(project, folder, "look" + ext, file);
    json out{{"picture", "art/preview/" + file}, {"take", take.number}, {"kind", kind}};
    if (next) {
        out["next"] = *next;
    }
    if (got.contains("times") && got.at("times").is_array() && got.at("times").size() <= 400) {
        out["times"] = got.at("times");
    }
    return answer(std::move(out), "drew art/preview/" + file);
}

api::CallResult check(const json& args, const Project& project) {
    onlyKeys(args, {"character", "name", "take"});
    const std::string who = plainName(args, "character");
    const std::string name = plainName(args, "name");
    const Take take = readTake(project, who, name, takeArgument(args));
    const PerformanceReport report = measureTake(project, take, who, name).report;
    json out = reportJson(report);
    out["take"] = take.number;
    return answer(std::move(out), report.findings.empty() ? "nothing measured is broken" : fmt::format("{} to mend", report.findings.size()));
}

api::CallResult publish(const json& args, const Project& project, const CharacterRun& run) {
    onlyKeys(args, {"character", "name", "take", "accept", "asset"});
    const Character who = character(project, plainName(args, "character"));
    const std::string name = plainName(args, "name");
    std::set<std::string> accept;
    if (args.contains("accept")) {
        if (!args.at("accept").is_array() || args.at("accept").size() > kFindings.size()) {
            bad("`accept` is not a list of findings");
        }
        for (const json& a : args.at("accept")) {
            if (!a.is_string() || std::ranges::find(kFindings, a.get<std::string>()) == kFindings.end()) {
                bad(fmt::format("`accept` takes {}", fmt::join(kFindings, ", ")));
            }
            accept.insert(a.get<std::string>());
        }
    }
    Published now = published(project, who.name);
    const std::string asset = args.contains("asset") ? plainName(args, "asset") : now.asset.empty() ? who.name + "_performance" : now.asset;
    if (asset != now.asset && there(project, fs::path("out") / (asset + ".glb"))) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("art/out/{}.glb is something else", asset), "give `asset` another name");
    }
    const Take take = readTake(project, who.name, name, takeArgument(args));
    const PerformanceReport report = measureTake(project, take, who.name, name).report;
    std::vector<std::string> open;
    for (const PerformanceFinding& f : report.findings) {
        if (!accept.contains(f.code)) {
            open.push_back(f.what);
        }
    }
    if (!open.empty()) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("take {} is not fit to publish: {}", take.number, fmt::join(open, "; ")),
               "mend it, or, when it is meant or cannot be seen, name the finding in `accept` and say so in your report", reportJson(report));
    }
    now.asset = asset;
    now.takes[name] = take.number;
    if (now.takes.size() > kMostPublished) {
        refuse(ToolErrorCode::FailedPrecondition, fmt::format("a character holds at most {} published performances", kMostPublished));
    }
    json takes = json::array();
    std::map<std::string, fs::path> files;
    json credit = json::array();
    for (const auto& [n, number] : now.takes) {
        const Take t = n == name ? take : readTake(project, who.name, n, number);
        if (t.modelSha != who.sha) {
            refuse(ToolErrorCode::FailedPrecondition, fmt::format("take {} of '{}' was made for another version of the model", t.number, n), "build it again");
        }
        files[n] = t.glb;
        takes.push_back(json{{"clip", n}, {"file", t.glb.string()}});
        for (const json& c : t.credit) {
            if (std::ranges::find(credit, c) == credit.end() && credit.size() < 200) {
                credit.push_back(c);
            }
        }
    }
    const RunFolder folder(project, fs::path("performances") / who.name);
    (void)runJob(run, "publish", json{{"model", who.model.string()}, {"takes", takes}}, folder, 900);
    const fs::path glb = folder.file("model.glb");
    // The file the engine will play holds every clip the character came with and every performance, joint for joint.
    const double limit = 0.1 * std::max(1.0f, who.unit);
    const auto same = [&](const fs::path& original, const std::string& clip) {
        const auto off = compareClips(original, glb, clip, 30.0);
        if (!off) {
            refuse(ToolErrorCode::Internal, "the published file is not right: " + off.error().message);
        }
        if (*off > limit) {
            refuse(ToolErrorCode::Internal, fmt::format("the published file is not right: '{}' is {:.2f} mm off", clip, *off));
        }
    };
    for (const auto& [clip, file] : files) {
        same(file, clip);
    }
    const auto before = clipLengths(who.model);
    if (!before) {
        refuse(ToolErrorCode::Internal, before.error().message);
    }
    for (const auto& [clip, seconds] : *before) {
        same(who.model, clip);
    }
    if (auto k = keepRunFile(folder.handle(), "model.glb", folderAt(project, "out"), asset + ".glb", ""); !k) {
        refuse(ToolErrorCode::Internal, "the file could not be put in art/out: " + k.error().message);
    }
    write(folderAt(project, fs::path("performances") / who.name), "published.json",
          json{{"version", 1}, {"asset", asset}, {"takes", now.takes}, {"credit", credit}});
    json out{{"file", fmt::format("art/out/{}.glb", asset)}, {"clip", name}, {"take", take.number}, {"seconds", take.made.seconds},
             {"performances", now.takes}, {"credit", credit}, {"accepted", accept},
             {"travels", !take.made.path.empty()},
             {"next", "bring the file into the project with asset.import; then performance.actor gives the sequence actor that plays it, with the "
                      "path when it travels. Hand that on to whoever changes the scene."}};
    return answer(std::move(out), fmt::format("published '{}' in art/out/{}.glb", name, asset));
}

// ADR-3254: the touches of a carried thing are one contact for each hand, from the first to the end of the last.
// ADR-3255: one that falls or is thrown is let go at a second of the take, where it touches nothing.
void joinCarried(std::vector<seq::PlannedContact>& contacts, const json& args) {
    const auto it = args.find("carry");
    const json release = args.value("release", json::object());
    if (!release.is_object()) {
        bad("`release` is not {\"<node>\": {\"at\": seconds of the take, \"to\": [x, y, z]}}");
    }
    if (it == args.end()) {
        if (!release.empty()) {
            bad("`release` is for a node that `carry` names too");
        }
        return;
    }
    if (!it->is_array() || std::ranges::any_of(*it, [](const json& v) { return !v.is_string() || v.get_ref<const std::string&>().empty(); })) {
        bad("`carry` is not a list of the scene's nodes, [\"<node>\"]");
    }
    std::ranges::stable_sort(contacts, {}, &seq::PlannedContact::from);
    const auto carried = it->get<std::set<std::string>>();
    for (const auto& [node, how] : release.items()) {
        if (!carried.contains(node)) {
            bad(fmt::format("`release` names '{}', and `carry` does not", node));
        }
    }
    for (const std::string& node : carried) {
        std::vector<seq::PlannedContact> kept;
        std::vector<std::pair<seq::PlannedContact, int>> hands;
        for (const seq::PlannedContact& c : contacts) {
            const auto same = std::ranges::find(hands, c.joint, [](const auto& h) { return h.first.joint; });
            if (c.withNode != node) {
                kept.push_back(c);
            } else if (same == hands.end()) {
                hands.emplace_back(c, 1);
                hands.back().first.carry = true;
            } else {
                same->first.to = std::max(same->first.to, c.to);
                ++same->second;
            }
        }
        if (hands.empty()) {
            bad(fmt::format("no hand touches '{}'", node), "`things` says which node each thing of the performance is, the put-down's too");
        }
        if (const auto let = release.find(node); let != release.end()) {
            seq::PlannedContact& last = std::ranges::max_element(hands, {}, [](const auto& h) { return h.first.from; })->first; // the one that has it last
            json how = *let;
            const bool timed = how.is_object() && how.contains("at") && how.at("at").is_number();
            const double at = timed ? how.at("at").get<double>() : 0.0;
            if (!timed || at <= last.from) {
                bad(fmt::format("`release` of '{}' needs `at`, the second of the take at which the hand lets go, after it took it at {:.2f} s", node, last.from));
            }
            how.erase("at");
            const auto made = seq::lettingGoFromJson(how);
            if (!made) {
                bad(fmt::format("`release` of '{}': {}", node, made.error().message));
            }
            last.release = *made;
            last.to = at;
            std::ranges::find(hands, last.joint, [](const auto& h) { return h.first.joint; })->second = 2;
        }
        for (const auto& [contact, touches] : hands) {
            if (touches < 2) {
                bad(fmt::format("the hand touches '{}' only once, at {:.2f} s: a put-down or a hand-over is missing", node, contact.from),
                    "give the performance a second meeting where the thing is let go, on a thing of its own, and name the same node for both in `things`; or say in `release` when it is dropped or thrown");
            }
            kept.push_back(contact);
        }
        contacts = std::move(kept);
    }
}

api::CallResult actor(const json& args, const Project& project) {
    onlyKeys(args, {"character", "name", "take", "node", "start", "position", "heading", "scale", "speed", "blend", "id", "partners", "things", "carry", "release"});
    const std::string who = plainName(args, "character");
    const std::string name = plainName(args, "name");
    int number = takeArgument(args);
    if (number == 0) {
        const Published p = published(project, who);
        const auto it = p.takes.find(name);
        if (it == p.takes.end()) {
            refuse(ToolErrorCode::FailedPrecondition, fmt::format("'{}' is not published for '{}'", name, who), "performance.publish it first");
        }
        number = it->second;
    }
    const Take take = readTake(project, who, name, number);
    seq::Actor a;
    a.node = text(args, "node", 200, true);
    a.id = args.contains("id") ? text(args, "id", 200, true) : who + "_" + name;
    seq::TravelPlace place;
    place.startSeconds = asked(args, "start", 0.0, 1.0e5, 0.0);
    if (const auto it = args.find("position"); it != args.end()) {
        if (!it->is_array() || it->size() != 3) {
            bad("`position` is not a list of three numbers");
        }
        for (int i = 0; i < 3; ++i) {
            const json& v = (*it)[static_cast<std::size_t>(i)];
            if (!v.is_number() || !std::isfinite(v.get<double>()) || std::abs(v.get<double>()) > 1.0e5) {
                bad("`position` is not a list of three numbers");
            }
            place.position[i] = static_cast<float>(v.get<double>());
        }
    }
    // The model may stand turned in its own file: `heading` is where the character looks, the node's turn is what gets it there.
    const auto heading = static_cast<float>(asked(args, "heading", -360.0, 360.0, 0.0));
    place.headingDegrees = heading - take.made.facing;
    place.scale = static_cast<float>(asked(args, "scale", 1.0e-3, 1.0e3, 1.0));
    const glm::vec3 stageAt = place.position;
    const float stageScale = place.scale;
    if (take.stage.is_object()) { // `position` and `heading` are the stage's, the same for everyone on it
        const json& own = take.stage.at("place").at(who);
        const auto x = static_cast<float>(numberIn(own.at("at").at(0), -1.0e5, 1.0e5)) * place.scale;
        const auto z = static_cast<float>(numberIn(own.at("at").at(1), -1.0e5, 1.0e5)) * place.scale;
        const float a = glm::radians(heading);
        place.position += glm::vec3((std::cos(a) * x) + (std::sin(a) * z), 0.0f, (std::cos(a) * z) - (std::sin(a) * x));
        place.headingDegrees += static_cast<float>(numberIn(own.at("heading"), -720.0, 720.0));
        place.scale *= static_cast<float>(numberIn(own.at("scale"), 1.0e-4, 1.0e4));
    }
    place.speed = static_cast<float>(asked(args, "speed", 0.25, 4.0, 1.0));
    std::vector<seq::TravelPoint> points;
    for (const MadeTake::PathPoint& p : take.made.path) {
        points.push_back({p.time, p.at, p.turn});
    }
    if (points.empty()) {
        points = {{0.0, {}, 0.0f}, {take.made.seconds, {}, 0.0f}};
    }
    a.keys = seq::travelKeys(points, place);
    seq::ClipCue cue;
    cue.timeSeconds = place.startSeconds;
    cue.clip = name;
    cue.speed = place.speed;
    // At the very start there is nothing to come out of but the model's own first clip, which nobody asked to see.
    cue.blendSeconds = static_cast<float>(asked(args, "blend", 0.0, 5.0, place.startSeconds > 0.0 ? 0.3 : 0.0));
    cue.playback = take.spec.value("loop", false) ? seq::ClipPlayback::Loop : seq::ClipPlayback::Once;
    cue.adjust = seq::PoseAdjust::Final;
    json partners = json::object(); // who else must be there, for the caller
    std::vector<std::string> unnamed;
    for (const json& c : measureTake(project, take, who, name).contacts) { // ADR-3284: on the cue of the one named first
        const auto vec = [](const json& v) { return glm::vec3(v.at(0).get<float>(), v.at(1).get<float>(), v.at(2).get<float>()); };
        if (c.contains("thing")) { // ADR-3250: the scene has its own wall there, and only the caller knows its name
            const std::string thing = c.at("thing").get<std::string>();
            const json named = args.value("things", json::object());
            if (named.is_object() && named.contains(thing)) {
                if (!named.at(thing).is_string() || named.at(thing).get_ref<const std::string&>().empty()) {
                    bad(fmt::format("`things.{}` is not the name of a node", thing));
                }
                cue.contacts.push_back({.from = c.at("from").get<double>(), .to = c.at("to").get<double>(), .joint = c.at("joint").get<std::string>(),
                                        .point = vec(c.at("point")), .withNode = named.at(thing).get<std::string>()});
            } else {
                unnamed.push_back(thing);
            }
            continue;
        }
        const std::string first = c.at("first").get<std::string>();
        const std::string second = c.at("second").get<std::string>();
        const std::string& other = first == who ? second : first;
        const json ids = args.value("partners", json::object());
        const std::string id = ids.is_object() && ids.contains(other) && ids.at(other).is_string() ? ids.at(other).get<std::string>() : other + "_" + name;
        if (!args.contains("take")) {
            const Published theirs = published(project, other);
            const auto it = theirs.takes.find(name);
            if (it == theirs.takes.end() || it->second != take.number) {
                refuse(ToolErrorCode::FailedPrecondition, fmt::format("take {} of '{}' was made with '{}', whose published take is {}", take.number, name, other,
                                                                      it == theirs.takes.end() ? std::string("none") : std::to_string(it->second)),
                       fmt::format("performance.publish take {} for '{}' too", take.number, other));
            }
        }
        partners[other] = id;
        if (first != who) {
            continue;
        }
        cue.contacts.push_back({.from = c.at("from").get<double>(), .to = c.at("to").get<double>(), .joint = c.at("joint").get<std::string>(),
                                .point = vec(c.at("point")), .part = {}, .withActor = id, .withJoint = c.at("otherJoint").get<std::string>(),
                                .withPoint = vec(c.at("otherPoint"))});
    }
    joinCarried(cue.contacts, args);
    a.clips.push_back(cue);
    a.entrySeconds = cue.blendSeconds;
    const double until = place.startSeconds + (take.made.seconds / place.speed);
    seq::Sequence s;
    s.name = "sequence";
    s.durationSeconds = until;
    s.actors.push_back(a);
    const json whole = s.toJson();
    const json& one = whole.at("actors").at(0);
    json out{{"actor", one}, {"patch", json::array({json{{"op", "add"}, {"path", "/sequence/actors/-"}, {"value", one}}})},
             {"patchWithoutSequence", json::array({json{{"op", "add"}, {"path", "/sequence"}, {"value", whole}}})},
             {"until", until}, {"nodeScale", place.scale},
             {"note", "`patch` is for document.patch in a project that has a sequence with actors, `patchWithoutSequence` for one that has none. The keys "
                      "carry the feet: move or turn the whole performance by asking again with another position or heading, not by editing keys. The "
                      "ground under it should be level: the path keeps the height it starts at, except on terrain for a body the scene moves."}};
    if (take.stage.is_object() && !take.stage.value("things", json::object()).empty()) {
        json there = json::object();
        for (const auto& [thing, t] : take.stage.at("things").items()) {
            const StageBox b = boxOf(t);
            const float turn = glm::radians(heading);
            const glm::vec3 mid((std::cos(turn) * b.at.x) + (std::sin(turn) * b.at.y), b.up + (0.5f * b.size.y), (std::cos(turn) * b.at.y) - (std::sin(turn) * b.at.x));
            const glm::vec3 at = stageAt + (mid * stageScale);
            const glm::vec3 size = b.size * stageScale;
            there[thing] = {{"middle", {at.x, at.y, at.z}}, {"size", {size.x, size.y, size.z}}, {"heading", b.turn + heading}};
        }
        out["things"] = there;
        out["thingsNote"] = std::string("the hands are right only where the scene has a surface where these boxes have theirs") +
                            (unnamed.empty() ? "" : "; ask again with `things` naming the scene's node for each, so that the scene knows of the touch and can answer it");
    }
    if (!partners.empty()) {
        out["partners"] = partners;
        out["together"] = "this was made with the others in `partners` (their actors' ids). Ask performance.actor for each of them with the same start, position, "
                          "heading, scale and speed; the ids must be these.";
    }
    return answer(std::move(out), fmt::format("'{}' from {:.2f} s to {:.2f} s", name, place.startSeconds, until));
}

} // namespace

const std::vector<CharacterToolSpec>& characterToolSpecs() {
    static const std::vector<CharacterToolSpec> specs{
        {"character.inspect", "Get to know a character",
         "Look at a rigged two-legged character (a GLB in the project) before it performs: which bone is which part, its size, which way it faces, the clips it "
         "came with, what its hands can reach, and a picture of it moving on the controls. Once per model; correct a part with `roles`. The model is not changed.",
         false, true},
        {"motion.add", "Add a motion to the project",
         "Take a clip from a motion file in the project (GLB, FBX or BVH, with any two-legged skeleton) as a motion performances can use on any character. "
         "Needs where it came from, its licence and who to credit. With `character`, also a picture of it on that body, how far it travels and its pace.",
         false, true},
        {"performance.build", "Make a take of a performance",
         "Turn a performance (poses with the second each is arrived at, clips, a path, layers of breath and laughter; the character-performance skill has every field) "
         "into a new take on an inspected character, and measure it. Earlier takes stay. For 2 to 4 characters who look at or touch each other, give `cast`, `place` "
         "and `meets` instead of `character` and `performance`: one clock, one stage, a take for each.",
         false, true},
        {"performance.look", "Look at a take",
         "Pictures of a take in art/preview/: `poses` (one per pose, the default), `motion` (evenly through it), `outline` (the body as a black shape, the test of "
         "whether the acting can be read), `sequence` (outlines, 32 to a picture, one `every` 0.125 s, to judge the timing; `next` in the answer is where to go on) or "
         "`film`.",
         false, true},
        {"performance.check", "Measure a take",
         "Measure a take as the engine plays it: feet that slide, joints that snap, limbs that stretch, a body in the floor, hands that miss, a loop that jumps. It does "
         "not judge the acting.",
         true, false},
        {"performance.publish", "Publish a performance",
         "Write art/out/<asset>.glb: the character with every clip it came with and every published performance as a clip. Refuses a take with findings unless they "
         "are named in `accept`.",
         false, true},
        {"performance.actor", "The sequence actor for a performance",
         "The exact sequence actor (as patches for document.patch) that plays a published performance on a node: when, where, facing which way, and the path when "
         "the performance travels.",
         true, false},
    };
    return specs;
}

bool isCharacterTool(std::string_view name) {
    return std::ranges::any_of(characterToolSpecs(), [&](const CharacterToolSpec& s) { return s.name == name; });
}

std::vector<Tool> characterToolDefinitions() {
    const json who = schema::string("The character's name, as given to character.inspect");
    const json what = schema::string("The performance's name; its clip is called this. Letters, digits, - and _.");
    const json take = schema::integer("Which take (default: the latest)", 1, kMostTakes);
    const json roles = json{{"type", "object"},
                            {"description", "Only for parts that were guessed wrong or not found: {\"hips\": \"Pelvis\", \"upperarm.L\": \"arm_l\", \"spine\": [\"spine1\", \"spine2\"]}"}};
    const std::map<std::string, json> schemas{
        {"character.inspect", schema::object({{"model", schema::string("The rigged GLB in the project (\"references/assets/robot.glb\")")},
                                              {"name", schema::string("What to call the character. Letters, digits, - and _.")},
                                              {"roles", roles},
                                              {"skin", schema::array(schema::string("A mesh of the model"), "Only for a model with fur or cards over its skin: the meshes that are skin, so that hands meet the body and not the fur")}},
                                             {"model", "name"})},
        {"motion.add", schema::object({{"file", schema::string("The motion file in the project: .glb, .fbx or .bvh")},
                                       {"clip", schema::string("Which clip, when the file has several")},
                                       {"name", schema::string("What to call the motion. Letters, digits, - and _.")},
                                       {"source", schema::string("Where it came from: the page or the collection")},
                                       {"licence", schema::string("The licence, by name (\"CC0 1.0\", \"CC BY 4.0\", \"the marketplace's standard licence\")")},
                                       {"credit", schema::string("Who made it, and the credit line the licence asks for")},
                                       {"character", schema::string("Optional: an inspected character to try it on")},
                                       {"roles", roles}},
                                      {"file", "name", "source", "licence", "credit"})},
        {"performance.build", schema::object({{"character", who}, {"name", what},
                                              {"performance", json{{"type", "object"}, {"description", "The performance: seconds, why, poses, clips, path, layers, style, loop, loose"}}},
                                              {"cast", json{{"type", "object"}, {"description", "Instead of character and performance: {\"<character>\": performance, ...} for 2 to 4 characters on one clock"}}},
                                              {"place", json{{"type", "object"}, {"description", "With cast: where each stands. {\"<character>\": {\"at\": [x, z], \"heading\": 90, \"scale\": 1}}, metres and degrees as in performance.actor (0 looks along +Z, 90 along +X)"}}},
                                              {"meets", json{{"type", "object"}, {"description", "With cast: {\"clap\": {\"from\": 2.3, \"to\": 2.43, \"hands\": [\"one.R\", \"two.L\"], \"point\": [x, y, z], \"normal\": [x, y, z]}}. The second may be one of `things`: [\"one.R\", \"wall\"]"}}},
                                              {"things", json{{"type", "object"}, {"description", "With cast (then one character is enough): boxes hands can rest on. {\"wall\": {\"at\": [x, z], \"size\": [wide, high, deep], \"up\": 0, \"heading\": 0}}. One that is caught also has \"gives\": {\"from\": 2.6, \"to\": 2.9, \"by\": [x, y, z]}: it goes on by that much, slowing to a stop, and the hands go with it"}}}},
                                             {"name"})},
        {"performance.look", schema::object({{"character", who}, {"name", what}, {"take", take},
                                             {"kind", schema::string("What to draw (default poses)", {"poses", "motion", "outline", "sequence", "film"})},
                                             {"angle", schema::number("Degrees round the character from its front (default 30; 90 is its left side)", -180.0, 180.0)},
                                             {"from", schema::number("From this second", 0.0)},
                                             {"to", schema::number("To this second", 0.0)},
                                             {"every", schema::number("For `sequence`: seconds from one outline to the next (default 0.125; 0.0667 or less to see a tremble)", 0.033, 1.0)},
                                             {"together", schema::boolean("For a take made with others: all of them on their stage; `angle` is then round the stage, 0 seen from +Z")}},
                                            {"character", "name"})},
        {"performance.check", schema::object({{"character", who}, {"name", what}, {"take", take}}, {"character", "name"})},
        {"performance.publish", schema::object({{"character", who}, {"name", what}, {"take", take},
                                                {"accept", schema::array(schema::string("A finding", kFindings), "Findings that are meant, or cannot be seen")},
                                                {"asset", schema::string("The file's name in art/out (default <character>_performance)")}},
                                               {"character", "name"})},
        {"performance.actor", schema::object({{"character", who}, {"name", what}, {"take", schema::integer("Which take (default: the published one)", 1, kMostTakes)},
                                              {"node", schema::string("The scene node that carries the character")},
                                              {"start", schema::number("When it begins, in timeline seconds (default 0)", 0.0)},
                                              {"position", schema::array(schema::number("metres"), "Where it begins: x, y, z (default the origin)", 3, 3)},
                                              {"heading", schema::number("Which way the character looks as it begins: degrees about the vertical, 0 along +Z, 90 along +X", -360.0, 360.0)},
                                              {"scale", schema::number("The node's scale (default 1)", 0.001)},
                                              {"speed", schema::number("How fast it plays (default 1)", 0.25, 4.0)},
                                              {"blend", schema::number("Seconds it takes to come out of what the character did before (default 0.3; 0 for one that begins at second 0)", 0.0, 5.0)},
                                              {"id", schema::string("The actor's name in the sequence (default <character>_<name>)")},
                                              {"things", json{{"type", "object"}, {"description", "For a performance whose hands rest on things: the scene's node that is there, {\"wall\": \"<node>\"}. The scene then records each touch, and light, sound or particles can answer it"}}},
                                              {"carry", schema::array(schema::string("The scene's node"), "Which of the nodes in `things` go with the hand from its first touch to its last: picked up, carried and put down, or handed over")},
                                              {"release", json{{"type", "object"}, {"description", "For nodes in `carry` that are dropped or thrown instead of put down: {\"<node>\": {\"at\": 2.4}} lets it fall from the hand at that second of the take, "
                                                                                                   "with the hand's speed. With \"to\": [x, y, z], a place in the scene, it is thrown and first comes down there; \"height\" is how many metres it "
                                                                                                   "rises over the hand, \"bounce\" 0 to 1 (default 0.25), \"spin\" turns a second, forwards"}}},
                                              {"partners", json{{"type", "object"}, {"description", "Only when the others of a take made together have ids of their own: {\"<character>\": \"<actor id>\"}"}}}},
                                             {"character", "name", "node"})},
    };
    std::vector<Tool> out;
    for (const CharacterToolSpec& s : characterToolSpecs()) {
        Tool t;
        t.definition.name = s.name;
        t.definition.title = s.title;
        t.definition.description = s.description;
        t.definition.inputSchema = schemas.at(s.name);
        ToolAnnotations a;
        a.requiresMainThread = false;
        if (s.launchesApp) {
            a.mutatesSession = true;
            a.supportsCancellation = true;
            a.expensive = true;
            a.permissions = {"read", "write", "subprocess"};
            a = withLive(a, LiveShow::Never, kLiveWhy);
        } else {
            a.readOnly = true;
            a.idempotent = true;
            a.permissions = {"read"};
            a = withLive(a, LiveShow::Safe);
        }
        t.definition.annotations = a;
        t.execute = [name = s.name](const json&, ToolContext&) {
            return ToolResult::failure(ToolErrorCode::Unavailable, fmt::format("'{}' runs only on AV Gen Studio's art lane, for its agents", name));
        };
        out.push_back(std::move(t));
    }
    return out;
}

std::string characterScript(const std::string& job, const json& args) {
    json modules = json::array();
    for (const CharacterModule& m : characterModules()) {
        modules.push_back(json::array({m.name, m.source}));
    }
    const json all{{"modules", std::move(modules)}, {"job", job}, {"args", args}};
    return fmt::format(R"PY(# Studio's character tools (fixed); the job is data
import base64 as _b64, json as _json, os as _os, sys as _sys, types as _types
import bpy as _bpy
_all = _json.loads(_b64.b64decode('{}').decode('utf-8'))
_bpy.ops.wm.read_factory_settings(use_empty=True)
for _n, _s in _all['modules']:
    _sys.modules[_n] = _types.ModuleType(_n)
for _n, _s in _all['modules']:
    exec(compile(_s, _n + '.py', 'exec'), _sys.modules[_n].__dict__)
_answer = getattr(_sys.modules['jobs'], _all['job'])(globals(), _all['args'])
with open(_os.path.join(_all['args']['folder'], 'answer.json'), 'w') as _f:
    _json.dump(_answer, _f)
result = {{'done': True}}
)PY",
                       base64Encode(all.dump(-1, ' ', false, json::error_handler_t::replace)));
}

api::CallResult callCharacterTool(const std::string& tool, const json& arguments, const fs::path& folder, const CharacterRun& run) {
    try {
        if (folder.empty()) {
            refuse(ToolErrorCode::FailedPrecondition, "no project is open in AV Gen Studio", "the person must open or create a project first");
        }
        if (projectFolderGone(folder)) {
            refuse(ToolErrorCode::FailedPrecondition, projectGoneMessage(folder), "");
        }
        std::error_code ec;
        fs::create_directories(folder / "art", ec);
        Project project{fs::weakly_canonical(folder, ec), fs::weakly_canonical(folder / "art", ec)};
        const json args = arguments.is_null() ? json::object() : arguments;
        if (tool == "performance.check") {
            return check(args, project);
        }
        if (tool == "performance.actor") {
            return actor(args, project);
        }
        const ArtFolderState before = scanArtFolder(folder);
        api::CallResult r = tool == "character.inspect"     ? inspectCharacter(args, project, run)
                            : tool == "motion.add"          ? addMotion(args, project, run)
                            : tool == "performance.build"   ? build(args, project, run)
                            : tool == "performance.look"    ? look(args, project, run)
                            : tool == "performance.publish" ? publish(args, project, run)
                                                            : api::CallResult::refused(ToolError{ToolErrorCode::NotFound, "not a character tool", "", nullptr});
        if (r.success) {
            json produced = json::array();
            for (const ProducedFile& f : producedFiles(folder, before, scanArtFolder(folder))) {
                produced.push_back(f.toJson());
            }
            r.result["produced"] = std::move(produced);
        }
        return r;
    } catch (const Refusal& r) {
        return api::CallResult::refused(r.error);
    } catch (const std::exception& e) { // a record under art/ with a value of the wrong kind
        return api::CallResult::refused(ToolError{ToolErrorCode::FailedPrecondition, fmt::format("a file under art/ is not as Studio wrote it: {}", shortText(e.what(), 300)),
                                                  "build the take again", nullptr});
    }
}

} // namespace avgen::ai
