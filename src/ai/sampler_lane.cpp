#include "ai/sampler_lane.hpp"

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/designer_lane.hpp"
#include "ai/run_files.hpp"
#include "ai/run_processes.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <thread>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace avgen::ai {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::string_view kLiveWhy = "Sampler takes the GPU and the CPU for its image to material, which a show cannot spare";
constexpr const char* kExecutableName = "Adobe Substance 3D Sampler";
constexpr std::size_t kResultCap = 4u << 20; // a job's result file, read at most this far
constexpr int kMinSize = 256;
constexpr int kMaxSize = 4096;
constexpr int kDefaultSize = 2048;
const std::regex kNamePattern{"^[a-z0-9][a-z0-9_-]{0,63}$"};
std::atomic<int> gScratchCounter{0};

bool executable(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}

fs::path resolvedPath(const fs::path& p) {
    std::error_code ec;
    fs::path out = fs::weakly_canonical(p, ec);
    return ec ? p : out;
}

bool inside(const fs::path& p, const fs::path& root) {
    const auto [r, q] = std::mismatch(root.begin(), root.end(), p.begin(), p.end());
    return r == root.end();
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

api::CallResult refused(ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    return api::CallResult::refused(ToolError{code, std::move(message), std::move(recovery), std::move(details)});
}

json readJson(const fs::path& p) {
    bool over = false;
    const auto text = readRunFile(p, kResultCap, over);
    const json j = text && !over ? json::parse(*text, nullptr, false) : json();
    return j.is_object() ? j : json::object();
}

// Into the project's art folder: never through a link left there.
Result<void> savePng(const fs::path& project, const fs::path& p, const scene::TextureData& t) {
    if (auto ok = clearArtTarget(project, p); !ok) {
        return ok;
    }
    return assets::writePng(p, t.width, t.height, std::span<const std::uint8_t>(t.data.data(), t.data.size()));
}

ToolAnnotations runAnnotations() {
    ToolAnnotations a;
    a.mutatesSession = true;
    a.idempotent = false;
    a.undoable = false;
    a.requiresMainThread = false;
    a.supportsCancellation = true;
    a.expensive = true;
    a.permissions = {"read", "write", "subprocess", "gpu"};
    return withLive(a, LiveShow::Never, kLiveWhy);
}

constexpr const char* kScript = R"PY(# AV Gen Studio's Sampler job (fixed): one image to one material. The job is data, never code.
import json, os, time, traceback
JOB = json.load(open(os.environ['AVGEN_SAMPLER_JOB']))
def put(key, value):
    path = JOB['result']
    try:
        data = json.load(open(path))
    except Exception:
        data = {}
    data[key] = value
    data[key + '_t'] = time.time()
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        json.dump(data, f, default=str)
    os.replace(tmp, path)
try:
    import substance_sampler as ss
    put('started', True)
    ss.create_project('avgen', JOB['project'])
    asset = ss.create_asset(JOB['name'])
    if JOB['method'] == 'b2m':
        option = ss.ImageImportOption.image_to_material_B2M
    else:
        option = ss.ImageImportOption.image_to_material_AI_powered
    asset.import_images([JOB['image']], 0, option)
    ss.wait_for_computation()
    put('computed', True)
    controller = ss.ExportController()
    asset.export_material(JOB['export'], name=JOB['name'], format=ss.MaterialExportFormat.png,
                          w_resolution=JOB['size'], h_resolution=JOB['size'], controller=controller)
    status = controller.wait_for(int(JOB['timeoutMs']))
    put('exported', {'status': str(status), 'files': sorted(os.listdir(JOB['export']))})
except Exception:
    put('error', traceback.format_exc()[-1500:])
)PY";

Result<pid_t> spawnGroup(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd,
                         const fs::path& log) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
    posix_spawn_file_actions_addchdir(&actions, cwd.c_str());
#else
    posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    std::vector<std::string> a = argv;
    std::vector<std::string> e = env;
    std::vector<char*> ca;
    for (std::string& s : a) {
        ca.push_back(s.data());
    }
    ca.push_back(nullptr);
    std::vector<char*> ce;
    for (std::string& s : e) {
        ce.push_back(s.data());
    }
    ce.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, a[0].c_str(), &actions, &attr, ca.data(), ce.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        return fail("cannot start Sampler: {}", std::strerror(rc));
    }
    return pid;
}

// The group, then any of Sampler's own programs that left it.
void killGroup(pid_t pid, const RunProcesses& run) {
    if (pid <= 0) {
        return;
    }
    (void)::killpg(pid, SIGKILL);
    const struct Rest {
        const RunProcesses& run;
        ~Rest() {
            if (!stopRunProcesses(run)) {
                log::warn("ai: Sampler: a process it started could not be stopped");
            }
        }
    } rest{run};
    int status = 0;
    for (int i = 0; i < 50; ++i) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if ((r == pid || (r < 0 && errno == ECHILD)) && ::killpg(pid, 0) != 0) {
            return;
        }
        (void)::killpg(pid, SIGKILL);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

} // namespace

fs::path samplerExecutable(const fs::path& app) { return app / "Contents" / "MacOS" / kExecutableName; }

fs::path locateSampler(std::string_view configured) {
    const fs::path app = configured.empty() ? fs::path(kSamplerDefaultApp) : fs::path(std::string(configured));
    return executable(samplerExecutable(app)) ? app : fs::path{};
}

const std::string& samplerScript() {
    static const std::string s = kScript;
    return s;
}

std::string samplerMapForFile(std::string_view fileName) {
    std::string stem{fileName};
    if (const std::size_t dot = stem.rfind('.'); dot != std::string::npos) {
        stem.resize(dot);
    }
    static const std::vector<std::pair<std::string, std::string>> kSuffixes{
        {"_BaseColor", "baseColor"}, {"_Normal", "normal"},       {"_Roughness", "roughness"}, {"_Metallic", "metallic"},
        {"_AmbientOcclusion", "ambientOcclusion"}, {"_Height", "height"}, {"_Opacity", "opacity"}};
    for (const auto& [suffix, map] : kSuffixes) {
        if (stem.size() > suffix.size() && stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return map;
        }
    }
    return {};
}

const std::vector<SamplerToolSpec>& samplerToolSpecs() {
    static const std::vector<SamplerToolSpec> specs{
        {"sampler.image_to_material", "Turn a photo into a material",
         "Turn one photo or scan of a real surface in the project (references/, references/web/ or art/) into a "
         "tileable PBR material with Substance 3D Sampler's Image to Material: art/materials/<name>/<name>_baseColor.png, "
         "_orm.png (R occlusion, G roughness, B metallic), _normal.png (OpenGL), _height.png, with the recipe in "
         "art/src/sampler/<name>.recipe.json. method ai (default, best for most photos) or b2m. Runs on this Mac with "
         "no network: nothing of the image leaves it. Seconds to a minute; a run is cut off when a show starts.",
         false, true},
    };
    return specs;
}

const SamplerToolSpec* findSamplerTool(std::string_view name) {
    for (const SamplerToolSpec& s : samplerToolSpecs()) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

bool isSamplerTool(std::string_view name) { return findSamplerTool(name) != nullptr; }

std::vector<Tool> samplerToolDefinitions() {
    std::vector<Tool> out;
    for (const SamplerToolSpec& s : samplerToolSpecs()) {
        Tool t;
        t.definition.name = s.name;
        t.definition.title = s.title;
        t.definition.description = s.description;
        t.definition.inputSchema = schema::object(
            {{"image", schema::string("The photo inside the project: PNG, JPEG, TIFF or EXR (\"references/web/brick_wall.jpg\")")},
             {"name", schema::string("What to call the material: the folder and the start of every file name. Lower case "
                                     "letters, digits, '_' and '-'.")},
             {"method", schema::string("ai (default): AI-powered Image to Material; b2m: the classic one, for flat, "
                                       "evenly lit photos",
                                       {"ai", "b2m"})},
             {"size", schema::integer("Width and height of the maps in pixels, a power of two (default 2048)", kMinSize, kMaxSize)}},
            {"image", "name"});
        t.definition.annotations = runAnnotations();
        t.execute = [name = s.name](const json&, ToolContext&) {
            return ToolResult::failure(ToolErrorCode::Unavailable,
                                       fmt::format("'{}' runs only on AV Gen Studio's art lane, for its art agent", name));
        };
        out.push_back(std::move(t));
    }
    return out;
}

AppStatus SamplerStatus::appStatus() const {
    AppStatus a;
    a.app = "sampler";
    a.title = artAppTitle("sampler");
    a.available = available;
    a.installed = installed;
    a.reason = reason;
    a.version = version;
    a.window = AppWindow::StudioOwned;
    a.needsGpu = true;
    a.capabilities = json{{"offline", true}, {"methods", json::array({"ai", "b2m"})}, {"maxSize", kMaxSize}};
    return a;
}

SamplerLane::~SamplerLane() { stop(); }

void SamplerLane::configure(SamplerConfig config) {
    {
        const std::lock_guard lock(mutex_);
        if (config == config_) {
            return;
        }
    }
    stop();
    const std::lock_guard lock(mutex_);
    config_ = std::move(config);
}

SamplerConfig SamplerLane::config() const {
    const std::lock_guard lock(mutex_);
    return config_;
}

SamplerStatus SamplerLane::status() const {
    const SamplerConfig c = config();
    SamplerStatus s;
    s.installed = !c.app.empty();
    if (!artSandboxSupported()) {
        s.reason = "Substance 3D Sampler runs with its network and the person's files closed by the macOS sandbox (sandbox-exec), which this "
                   "machine does not have";
    } else if (c.app.empty()) {
        s.reason = "Substance 3D Sampler was not found: install it with Adobe Creative Cloud";
    } else if (!executable(samplerExecutable(c.app))) {
        s.reason = "this Substance 3D Sampler has no executable";
    } else if (c.tempParent.empty()) {
        s.reason = "the art lane has no temporary folder";
    }
    s.available = s.reason.empty();
    if (s.installed) {
        s.version = designerVersion(c.app);
    }
    return s;
}

fs::path SamplerLane::scratch() const {
    const std::lock_guard lock(mutex_);
    return scratch_;
}

Result<void> SamplerLane::ensureScratchLocked() {
    if (!scratch_.empty()) {
        return {};
    }
    std::error_code ec;
    const fs::path dir = config_.tempParent / fmt::format("avgen-sampler-{}-{}", ::getpid(), gScratchCounter.fetch_add(1));
    fs::create_directories(dir, ec);
    if (ec) {
        return fail("cannot make the Sampler lane's scratch folder: {}", ec.message());
    }
    scratch_ = resolvedPath(dir);
    return {};
}

bool SamplerLane::cancelRunning() {
    stops_.stop(); // before the kill, so whoever sees the process die sees why
    RunProcesses run;
    {
        const std::lock_guard lock(handleMutex_);
        if (running_ <= 0) {
            return false;
        }
        (void)::killpg(running_, SIGKILL);
        run = runningRun_;
    }
    // What left the group. A short look, as this may be the main thread: the job's own thread takes the time it needs.
    (void)stopRunProcesses(run, std::chrono::milliseconds{100});
    return true;
}

void SamplerLane::stop() {
    (void)cancelRunning();
    fs::path dir;
    {
        const std::lock_guard lock(mutex_);
        dir = scratch_;
        scratch_.clear();
    }
    if (!dir.empty()) {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}

api::CallResult SamplerLane::call(const std::string& tool, const json& arguments, const fs::path& project,
                                  const std::function<bool()>& asked) {
    const std::function<bool()> cancelled = stops_.during(asked);
    if (!isSamplerTool(tool)) {
        return refused(ToolErrorCode::NotFound, fmt::format("'{}' is not a Sampler tool", tool));
    }
    if (const SamplerStatus s = status(); !s.available) {
        return refused(ToolErrorCode::Unavailable, "Substance 3D Sampler is not available: " + s.reason,
                       "make the material with Designer or Blender instead, and say why in the report");
    }
    if (project.empty()) {
        return refused(ToolErrorCode::FailedPrecondition, "no project is open in AV Gen Studio",
                       "the person must open or create a project first");
    }
    if (projectFolderGone(project)) {
        return refused(ToolErrorCode::FailedPrecondition, projectGoneMessage(project));
    }
    if (!arguments.is_object()) {
        return refused(ToolErrorCode::InvalidArguments, "the arguments must be an object");
    }
    static const std::set<std::string> kKeys{"image", "name", "method", "size"};
    for (const auto& [key, value] : arguments.items()) {
        if (!kKeys.contains(key)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not an argument of {}", key, tool),
                           "Sampler runs only Studio's own job: name the image, the material and the method");
        }
    }
    std::string name;
    std::string method;
    int size = kDefaultSize;
    fs::path image;
    try {
        name = arguments.value("name", std::string{});
        method = arguments.value("method", std::string("ai"));
        size = arguments.value("size", kDefaultSize);
        if (!arguments.contains("image") || !arguments.at("image").is_string()) {
            return refused(ToolErrorCode::InvalidArguments, "name the photo to turn into a material");
        }
        const fs::path root = resolvedPath(project);
        const fs::path given{arguments.at("image").get<std::string>()};
        image = resolvedPath(given.is_absolute() ? given : root / given);
        std::error_code ec;
        const std::string ext = lower(image.extension().string());
        const bool allowedFolder = inside(image, root / "references") || inside(image, root / "art");
        if (!inside(image, root) || !allowedFolder || !fs::is_regular_file(image, ec) ||
            (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".tif" && ext != ".tiff" && ext != ".exr")) {
            return refused(ToolErrorCode::NotFound,
                           fmt::format("there is no PNG, JPEG, TIFF or EXR '{}' in the project's references/ or art/", given.string()),
                           "fetch the photo into references/web/ first, or name one the person placed in the project");
        }
    } catch (const json::exception& e) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("an argument has the wrong type: {}", e.what()));
    }
    if (!std::regex_match(name, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable name", name),
                       "lower case letters, digits, '_' and '-', starting with a letter or digit");
    }
    if (method != "ai" && method != "b2m") {
        return refused(ToolErrorCode::InvalidArguments, "method is ai or b2m");
    }
    if (size < kMinSize || size > kMaxSize || (size & (size - 1)) != 0) {
        return refused(ToolErrorCode::OutOfRange, fmt::format("size {} is not a power of two from {} to {}", size, kMinSize, kMaxSize));
    }

    // ---- one Sampler at a time ----
    {
        const std::lock_guard handle(handleMutex_);
        if (running_ >= 0) {
            return refused(ToolErrorCode::Busy, "Sampler is already making another material", "wait for it to finish");
        }
        running_ = 0;
    }
    struct Release {
        SamplerLane& lane;
        ~Release() {
            const std::lock_guard lock(lane.handleMutex_);
            lane.running_ = -1;
            lane.runningRun_ = {};
        }
    } release{*this};
    const SamplerConfig c = config();
    fs::path runDir;
    {
        const std::lock_guard lock(mutex_);
        if (auto s = ensureScratchLocked(); !s) {
            return refused(ToolErrorCode::Internal, s.error().message);
        }
        runDir = scratch_ / fmt::format("job-{}", ++runs_);
    }
    std::error_code ec;
    fs::remove_all(runDir, ec);
    fs::create_directories(runDir / "export", ec);
    fs::create_directories(runDir / "project", ec);
    // Sampler opens Studio's copy of the picture, not the project's file, which a script that still runs could change
    // after it was checked (ADR-3457).
    const fs::path ownImage = runDir / ("image" + lower(image.extension().string()));
    {
        const auto from = openRunFolder(image.parent_path());
        const auto to = openRunFolder(runDir);
        const Result<void> copied = !from ? Result<void>(std::unexpected(from.error()))
                                    : !to ? Result<void>(std::unexpected(to.error()))
                                          : keepRunFile(*from, image.filename().string(), *to, ownImage.filename().string(), "");
        if (!copied) {
            fs::remove_all(runDir, ec);
            return refused(ToolErrorCode::InvalidArguments, "the picture could not be read: " + copied.error().message);
        }
    }
    const fs::path result = runDir / "result.json";
    // Only Sampler's own programs are stopped by the mark: what it asks of Creative Cloud's services is the person's.
    const RunProcesses mine{.mark = newRunMark(), .within = c.app};
    const json job{{"image", ownImage.string()},
                   {"name", name},
                   {"method", method},
                   {"size", size},
                   {"project", (runDir / "project").string()},
                   {"export", (runDir / "export").string()},
                   {"result", result.string()},
                   {"timeoutMs", std::chrono::duration_cast<std::chrono::milliseconds>(c.jobTimeout).count()}};
    {
        std::ofstream(runDir / "job.json") << job.dump(2);
        std::ofstream(runDir / "job.py") << samplerScript();
        const auto wall = personalWallProfile(
            {.home = c.home, .job = runDir, .readRoots = {resolvedPath(c.app)}, .denyNetwork = true, .runMark = mine.mark});
        if (!wall) {
            fs::remove_all(runDir, ec);
            return refused(ToolErrorCode::Internal, wall.error().message);
        }
        std::ofstream(runDir / "wall.sb") << *wall;
    }
    const fs::path outRel = fs::path("art") / "materials" / name;
    const fs::path recipeRel = fs::path("art") / "src" / "sampler" / (name + ".recipe.json");
    const ArtFolderState before = scanArtFolder(project);

    // A normal launch's environment, plus where the job is.
    std::vector<std::string> env;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        if (std::string_view(*e).rfind("AVGEN_SAMPLER_JOB=", 0) != 0) {
            env.emplace_back(*e);
        }
    }
    env.push_back("AVGEN_SAMPLER_JOB=" + (runDir / "job.json").string());
    const auto began = std::chrono::steady_clock::now();
    auto pid = spawnGroup(sandboxedArgv(runDir / "wall.sb",
                                        {samplerExecutable(c.app).string(), "--run-script-silent", (runDir / "job.py").string()}),
                          env, runDir, runDir / "sampler.log");
    if (!pid) {
        return refused(ToolErrorCode::Internal, pid.error().message);
    }
    {
        const std::lock_guard lock(handleMutex_);
        running_ = *pid;
        runningRun_ = mine;
    }
    const auto abandon = [&](ToolErrorCode code, const std::string& message, const std::string& recovery) {
        killGroup(*pid, mine);
        std::vector<std::string> removed;
        for (const ProducedFile& f : producedFiles(project, before, scanArtFolder(project), &removed)) {
            std::error_code rm;
            fs::remove(project / f.path, rm);
        }
        return refused(code, message, recovery, json{{"produced", json::array()}});
    };
    std::optional<std::chrono::steady_clock::time_point> doneAt;
    for (;;) {
        int status = 0;
        const pid_t w = ::waitpid(*pid, &status, WNOHANG);
        const json r = readJson(result);
        if (cancelled && cancelled()) {
            return abandon(ToolErrorCode::Cancelled, "sampler.image_to_material was cut off: AV Gen stopped Sampler",
                           "do not retry it now");
        }
        if (r.contains("error")) {
            return abandon(ToolErrorCode::Internal, "Sampler could not make the material: " + r.at("error").get<std::string>(),
                           "try the other method, or another photo");
        }
        if (r.contains("exported") && !doneAt) {
            doneAt = std::chrono::steady_clock::now();
        }
        if (w == *pid) {
            break;
        }
        if (doneAt && std::chrono::steady_clock::now() - *doneAt > c.exitGrace) {
            break; // the job is done; Sampler did not exit on its own: the group is killed below
        }
        if (!doneAt && std::chrono::steady_clock::now() - began > c.jobTimeout) {
            return abandon(ToolErrorCode::Busy, "Sampler ran too long and was stopped", "try a smaller size");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    killGroup(*pid, mine); // whatever is left of the group (Sampler, if it did not exit; its helpers)
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    const json done = readJson(result);
    if (!done.contains("exported")) {
        return abandon(ToolErrorCode::Internal, "Sampler quit without making the material",
                       "the person opens Sampler once to check it starts, then try again");
    }

    // ---- the shared names: baseColor, orm (packed), normal (OpenGL), height, opacity ----
    std::map<std::string, fs::path> byMap;
    for (fs::directory_iterator it(runDir / "export", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string map = samplerMapForFile(it->path().filename().string());
        if (!map.empty() && it->path().extension() == ".png") {
            byMap[map] = it->path();
        }
    }
    if (!byMap.contains("baseColor")) {
        return abandon(ToolErrorCode::Internal, "Sampler exported no base colour", "try the other method");
    }
    json maps = json::object();
    std::string normalNote;
    const auto load = [&](const char* m) -> std::optional<scene::TextureData> {
        if (!byMap.contains(m)) {
            return std::nullopt;
        }
        if (!checkRunFile(byMap.at(m))) {
            return std::nullopt; // a link or a pipe, not a map Sampler wrote
        }
        auto t = assets::loadImage(byMap.at(m), false);
        if (!t || t->format == scene::TextureFormat::Rgba32Float) {
            return std::nullopt;
        }
        return *t;
    };
    const auto write = [&](const std::string& map, const scene::TextureData& t) -> bool {
        const std::string file = fmt::format("{}_{}.png", name, map);
        if (!savePng(project, project / outRel / file, t)) {
            return false;
        }
        maps[map] = (outRel / file).generic_string();
        return true;
    };
    bool ok = true;
    if (auto base = load("baseColor")) {
        ok = write("baseColor", *base);
    }
    auto height = load("height");
    if (ok) {
        if (auto normal = load("normal")) {
            const NormalConvention conv = height ? measureNormalConvention(*normal, *height) : NormalConvention::Unknown;
            if (conv == NormalConvention::OpenGL) {
                normalNote = "measured OpenGL against the height map; kept";
            } else {
                flipNormalGreen(*normal);
                normalNote = conv == NormalConvention::DirectX ? "measured DirectX against the height map; written OpenGL"
                                                               : "taken as DirectX (Substance's convention); written OpenGL";
            }
            ok = write("normal", *normal);
        }
    }
    if (ok && (byMap.contains("ambientOcclusion") || byMap.contains("roughness") || byMap.contains("metallic"))) {
        auto ao = load("ambientOcclusion");
        auto rough = load("roughness");
        auto metal = load("metallic");
        auto orm = packOrm(ao ? &*ao : nullptr, rough ? &*rough : nullptr, metal ? &*metal : nullptr, nullptr);
        ok = orm && write("orm", *orm);
    }
    if (ok && height) {
        ok = write("height", *height);
    }
    if (ok) {
        if (auto opacity = load("opacity")) {
            ok = write("opacity", *opacity);
        }
    }
    fs::remove_all(runDir, ec);
    if (!ok) {
        return abandon(ToolErrorCode::Internal, "cannot write the material's maps", "");
    }
    const fs::path root = resolvedPath(project);
    const std::string imageRel = fs::relative(image, root).generic_string();
    json replay{{"image", imageRel}, {"name", name}, {"method", method}, {"size", size}};
    for (const auto& [file, text] :
         {std::pair{project / outRel / "handoff.json",
                    json{{"step", "sampler.image_to_material"}, {"image", imageRel}, {"method", method}, {"size", size},
                         {"maps", maps}, {"normal", "opengl"}, {"units", "tileable 0..1 UV"}}},
          std::pair{project / recipeRel, json{{"tool", "sampler.image_to_material"}, {"arguments", replay}, {"maps", maps}}}}) {
        if (clearArtTarget(project, file)) {
            std::ofstream(file, std::ios::trunc) << text.dump(2) << "\n";
        }
    }
    std::vector<std::string> removed;
    const std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    json producedJson = json::array();
    for (const ProducedFile& f : produced) {
        producedJson.push_back(f.toJson());
    }
    api::CallResult r;
    r.result = json{{"maps", maps}, {"folder", outRel.generic_string()}, {"source", recipeRel.generic_string()},
                    {"method", method}, {"size", size}, {"seconds", seconds}, {"normal", normalNote},
                    {"produced", producedJson}, {"removed", removed}};
    std::string list;
    for (const auto& [k, v] : maps.items()) {
        list += (list.empty() ? "" : ", ") + k;
    }
    r.summary = fmt::format("made {} from {} with Sampler ({}) in {:.0f} s: {}", name, imageRel, method, seconds, list);
    return r;
}

} // namespace avgen::ai
