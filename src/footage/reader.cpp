#include "footage/reader.hpp"

#include "footage/process.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/run_processes.hpp"
#include "assets/video_writer.hpp"
#include "core/hash.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace avgen::footage {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::uint32_t kReadSide = 1280; // the longer side of what is read: the body is looked at in a 256-pixel crop
constexpr double kGuessedRate = 60.0; // seconds of work for a second of footage, until one was measured here

std::string envOr(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
}

std::mutex& settingMutex() {
    static std::mutex m;
    return m;
}
fs::path& settingFolder() {
    static fs::path p;
    return p;
}

std::optional<ReaderStandIn>& standInSlot() {
    static std::optional<ReaderStandIn> s;
    return s;
}
std::optional<ReaderStandIn> standIn() {
    const std::lock_guard lock(settingMutex());
    return standInSlot();
}

// What was already read and compared: path, size and time of change -> its hash. A read of 7 GB is done once.
Result<std::string> hashOnce(const fs::path& file, std::uint64_t size, const std::function<bool()>& cancelled) {
    struct Known {
        std::uint64_t size = 0;
        fs::file_time_type at;
        std::string sha;
    };
    static std::mutex m;
    static std::map<std::string, Known> known;
    std::error_code ec;
    const fs::file_time_type at = fs::last_write_time(file, ec);
    if (ec) {
        return fail("cannot read '{}': {}", file.filename().string(), ec.message());
    }
    {
        const std::lock_guard lock(m);
        if (const auto it = known.find(file.string()); it != known.end() && it->second.size == size && it->second.at == at) {
            return it->second.sha;
        }
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return fail("cannot read '{}'", file.filename().string());
    }
    Sha256 h;
    std::vector<char> block(std::size_t{4} << 20);
    while (in) {
        if (cancelled && cancelled()) {
            return fail("stopped");
        }
        in.read(block.data(), static_cast<std::streamsize>(block.size()));
        h.update(std::string_view(block.data(), static_cast<std::size_t>(in.gcount())));
    }
    std::string sha = h.finishHex();
    const std::lock_guard lock(m);
    known[file.string()] = {size, at, sha};
    return sha;
}

struct Fd {
    int n = -1;
    Fd() = default;
    explicit Fd(int v) : n(v) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { close(); }
    void close() {
        if (n >= 0) {
            ::close(n);
        }
        n = -1;
    }
};

constexpr const char* kTakePrefix = "avgen-take-";

// Folders of a read whose Studio is no longer running.
void clearLeftBehind(const fs::path& in) {
    std::error_code ec;
    for (fs::directory_iterator it(in, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!name.starts_with(kTakePrefix) || it->is_symlink(ec)) {
            continue;
        }
        const long pid = std::strtol(name.c_str() + std::strlen(kTakePrefix), nullptr, 10);
        struct stat s {};
        if (pid > 0 && ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH && ::lstat(it->path().c_str(), &s) == 0 &&
            s.st_uid == ::getuid()) {
            std::error_code gone;
            fs::remove_all(it->path(), gone);
        }
    }
}

struct TakeFolder { // 0700, gone with this object
    fs::path path;
    ~TakeFolder() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }
};

fs::path ratesFile(const fs::path& cache) { return cache / "measured.json"; }

void rememberRate(const fs::path& cache, double footage, double took) {
    std::vector<double> last;
    std::ifstream in(ratesFile(cache));
    if (in) {
        const json j = json::parse(in, nullptr, false);
        if (j.is_array()) {
            for (const json& v : j) {
                if (v.is_number() && v.get<double>() > 0.0) {
                    last.push_back(v.get<double>());
                }
            }
        }
    }
    last.push_back(took / std::max(footage, 0.1));
    if (last.size() > 5) {
        last.erase(last.begin(), last.end() - 5);
    }
    std::ofstream(ratesFile(cache)) << json(last).dump();
}

} // namespace

std::vector<ReaderFile> readerFiles() { // the revisions tools/film_motion/install.sh names
    if (const auto s = standIn()) {
        return s->files;
    }
    static const std::vector<ReaderFile> all{
        {"body_video_native77.yaml", "796a306aca61e0c928888a23d74996740795bfa7cd1735bdc184d1e5274a02d7", 1286, false},
        {"motion_stats_raw.npz", "b7719b634e0fc1f001005605d117d77448c8d4a110923149df58529c68112ed6", 21320, false},
        {"motion_native77_e774_s292175.ckpt", "c7790f4587e518bcea40cb8281c9be2233d37f6caa668835462542760dcf82aa", 187134331, false},
        {"body_s240000.ckpt", "e244d27f2834eb6382c5f6b9cbf2a38681b685514a1b2e86f8f3d2592d614959", 3538753341, false},
        {"vitpose.pth", "8e3eec71dbd6bb745eba8c6debe3e4b97bcfd1d01f300099f2eedf50b9a80c8e", 3388483384, false},
        {"SOMA_neutral.npz", "5829af4a5333abdba5ad449360b868faacee99d395971e62f35c0e7169432b63", 26608121, true},
        {"SOMA_procedural_transforms.json", "9853e19ab51625ffaa7d9e7ccf0e443272c2740837604e6bacd66604e8edf509", 20045, true},
        {"SOMA_template_rig.usda", "a952cb7bdf4ccd801e355d53122d395b985b69d0d9181439edad5081bb171856", 28306038, true},
        {"correctives_model.pt", "411d061a651051a7a4ec941543495d35eac21e5a7a69c8ce042b89cd12772a43", 70549157, true},
    };
    return all;
}

ReaderCheck checkReader(const fs::path& folder, bool contents, const std::function<bool()>& cancelled) {
    ReaderCheck out;
    std::error_code ec;
    if (folder.empty() || !fs::is_directory(folder, ec)) {
        out.problems.push_back(folder.empty() ? "no folder was chosen" : fmt::format("there is no folder '{}'", folder.string()));
        return out;
    }
    const auto first = [&](std::initializer_list<const char*> names) {
        for (const char* n : names) {
            if (fs::exists(folder / n, ec)) {
                return folder / n;
            }
        }
        return folder / *names.begin();
    };
    out.reader.weights = first({"weights", "downloads/gem-x-weights"});
    out.reader.body = first({"body", "downloads/soma-x-v0.3.3"});
    out.reader.python = first({"env/bin/python", "envs/gemx/bin/python"});
    for (const ReaderFile& f : readerFiles()) {
        const fs::path at = (f.body ? out.reader.body : out.reader.weights) / f.name;
        const std::uint64_t size = fs::is_regular_file(at, ec) ? fs::file_size(at, ec) : 0;
        if (size == 0 || ec) {
            out.problems.push_back(fmt::format("{} is missing", f.name));
        } else if (size != f.bytes) {
            out.problems.push_back(fmt::format("{} is not the published file (its size is different)", f.name));
        } else if (contents) {
            const auto sha = hashOnce(at, size, cancelled);
            if (!sha) {
                out.problems.push_back(fmt::format("{}: {}", f.name, sha.error().message));
            } else if (*sha != f.sha256) {
                out.problems.push_back(fmt::format("{} is not the published file (its contents are different)", f.name));
            }
        }
        if (cancelled && cancelled()) {
            return out;
        }
    }
    if (::access(out.reader.python.c_str(), X_OK) != 0) {
        out.problems.push_back("its Python environment is missing");
    } else {
        bool program = false;
        for (fs::directory_iterator it(out.reader.python.parent_path().parent_path() / "lib", ec), end; !ec && it != end; it.increment(ec)) {
            program = program || fs::is_regular_file(it->path() / "site-packages" / "gem" / "inference" / "body_video.py", ec);
        }
        if (!program) {
            out.problems.push_back("GEM-X itself is missing from its Python environment");
        }
    }
    out.ready = out.problems.empty();
    return out;
}

std::optional<ReaderStandIn> readerStandIn() { return standIn(); }

void setReaderStandIn(std::optional<ReaderStandIn> s) {
    const std::lock_guard lock(settingMutex());
    standInSlot() = std::move(s);
}

void setReaderFolder(fs::path folder) {
    const std::lock_guard lock(settingMutex());
    settingFolder() = std::move(folder);
}

fs::path readerFolder() {
    {
        const std::lock_guard lock(settingMutex());
        if (!settingFolder().empty()) {
            return settingFolder();
        }
    }
    return envOr("AVGEN_FILM_READER");
}

fs::path readerCache() {
    if (const std::string set = envOr("AVGEN_FILM_CACHE"); !set.empty()) {
        return set;
    }
    return fs::path(envOr("HOME")) / "Library" / "Caches" / "avgen" / "film-reader";
}

double expectedRate(const fs::path& cache) {
    std::ifstream in(ratesFile(cache));
    if (!in) {
        return kGuessedRate;
    }
    const json j = json::parse(in, nullptr, false);
    double sum = 0.0;
    int n = 0;
    if (j.is_array()) {
        for (const json& v : j) {
            if (v.is_number()) {
                sum += v.get<double>();
                ++n;
            }
        }
    }
    return n > 0 ? sum / n : kGuessedRate;
}

std::expected<ReadMotion, ReadFailure> readClip(const Reader& reader, const ReadRequest& request, const std::function<bool()>& cancelled,
                                                const ReadProgress& progress) {
    const auto no = [](std::string why) { return std::unexpected(ReadFailure{false, std::move(why)}); };
    const auto stopped = [&] { return cancelled && cancelled(); };
    const auto stop = [] { return std::unexpected(ReadFailure{true, "the read was stopped"}); };
    const double length = request.to - request.from;
    if (!(length >= kShortestClip - 1e-6) || !(length <= kLongestClip + 1e-6)) {
        return no(fmt::format("a clip is {} to {} seconds long; this one is {:.1f}", kShortestClip, kLongestClip, length));
    }
    if (!ai::artSandboxSupported()) {
        return no("filmed takes can be read on a Mac only");
    }
    std::error_code ec;
    fs::create_directories(request.cache, ec);
    if (ec) {
        return no(fmt::format("cannot make the reader's work folder: {}", ec.message()));
    }

    // One at a time on this machine, whichever window or program asks.
    Fd lock(::open((request.cache / "reading.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (lock.n < 0) {
        return no(fmt::format("cannot make the reader's lock: {}", std::strerror(errno)));
    }
    while (::flock(lock.n, LOCK_EX | LOCK_NB) != 0) {
        if (stopped()) {
            return stop();
        }
        progress(0.0, "waiting for another take to be read");
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
    }
    const auto began = std::chrono::steady_clock::now();

    const fs::path temp = fs::temp_directory_path(ec);
    if (ec) {
        return no("there is no temporary folder");
    }
    clearLeftBehind(temp);
    std::string pattern = (temp / fmt::format("{}{}-XXXXXX", kTakePrefix, ::getpid())).string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        return no(fmt::format("cannot make a temporary folder: {}", std::strerror(errno)));
    }
    TakeFolder take{fs::weakly_canonical(pattern, ec)};

    // The take at 30 frames a second and upright, and where the person is in each frame.
    ReadMotion out;
    std::unique_ptr<assets::VideoWriter> writer;
    json people = json::array();
    std::string trouble;
    const auto expected = static_cast<double>(std::max(1.0, length * kReadRate));
    const auto frames = read(request.video, request.from, request.to, kReadRate, kReadSide, [&](std::size_t k, const Picture& p) {
        while (readingHeld() && !stopped()) {
            progress(0.12 * static_cast<double>(k) / expected, "waiting for the live show to end");
            std::this_thread::sleep_for(std::chrono::milliseconds{250});
        }
        if (stopped()) {
            return false;
        }
        const std::uint32_t w = p.width & ~1u;
        const std::uint32_t h = p.height & ~1u;
        if (!writer) {
            assets::VideoSettings s;
            s.width = w;
            s.height = h;
            s.fps = kReadRate;
            s.quality = 95;
            s.backend = "native";
            auto made = assets::openVideoWriter(take.path / "take.mp4", s);
            if (!made) {
                trouble = made.error().message;
                return false;
            }
            writer = std::move(*made);
        }
        std::vector<std::uint8_t> even(std::size_t{w} * h * 4);
        for (std::uint32_t y = 0; y < h; ++y) {
            std::memcpy(even.data() + std::size_t{y} * w * 4, p.rgba.data() + std::size_t{y} * p.width * 4, std::size_t{w} * 4);
        }
        if (auto wrote = writer->writeFrame(even); !wrote) {
            trouble = wrote.error().message;
            return false;
        }
        const auto seen = findPerson(p, false);
        if (!seen) {
            trouble = seen.error().message;
            return false;
        }
        json one = json::object();
        if (seen->found) {
            const Box& b = seen->box;
            one["box"] = {b.x, 1.0 - b.y - b.h, b.w, b.h}; // from the bottom left, as the script takes it
            one["confidence"] = seen->confidence;
            out.crowded += seen->people > 1 ? 1 : 0;
        } else {
            ++out.unseen;
        }
        people.push_back(std::move(one));
        progress(0.12 * static_cast<double>(k + 1) / expected, "finding the person");
        return true;
    });
    if (stopped()) {
        return stop();
    }
    if (!trouble.empty()) {
        return no(fmt::format("the take could not be prepared: {}", trouble));
    }
    if (!frames) {
        return no(frames.error().message);
    }
    if (!writer) {
        return no("there are no pictures in this part of the video");
    }
    if (auto done = writer->finish(); !done) {
        return no(fmt::format("the take could not be prepared: {}", done.error().message));
    }
    writer.reset();
    out.frames = people.size();
    if (out.unseen * 2 > out.frames) {
        return no(fmt::format("no person was found in {} of its {} frames", out.unseen, out.frames));
    }
    const auto scripts = standIn();
    std::ofstream(take.path / "people.json") << people.dump();
    std::ofstream(take.path / "read_take.py") << (scripts ? scripts->readTake : readTakeScript());
    std::ofstream(take.path / "to_bvh.py") << (scripts ? scripts->toBvh : toBvhScript());

    // The sandbox: this folder and the work folder writable, the installation and its Python readable, nothing else of the home.
    ai::ArtSandbox box;
    box.home = envOr("HOME");
    box.project = take.path;
    box.art = take.path;
    box.scratch = request.cache;
    const fs::path environment = reader.python.parent_path().parent_path();
    const fs::path interpreter = fs::weakly_canonical(reader.python, ec);
    box.readRoots = {reader.weights, reader.body, environment};
    box.executables = {interpreter.parent_path().parent_path()};
    box.names = {reader.python};
    box.denyGpu = true;
    box.runMark = ai::newRunMark();
    auto profile = ai::artSandboxProfile(box);
    if (!profile) {
        return no(profile.error().message);
    }
    std::ofstream(take.path / "sandbox.sb") << *profile;
    const std::vector<std::string> env{
        "PATH=/usr/bin:/bin", "LANG=en_US.UTF-8", "PYTHONDONTWRITEBYTECODE=1", "PYTHONNOUSERSITE=1", "HF_HUB_OFFLINE=1",
        "OMP_NUM_THREADS=4", "OPENBLAS_NUM_THREADS=4", "VECLIB_MAXIMUM_THREADS=4", "MPLCONFIGDIR=" + (request.cache / "mpl").string(),
        "HOME=" + request.cache.string(), "WARP_CACHE_PATH=" + (request.cache / "warp").string(), "TMPDIR=" + take.path.string(),
        "AVGEN_TAKE_FOLDER=" + take.path.string()};
    const auto python = [&](std::vector<std::string> args) {
        std::vector<std::string> argv{"/usr/bin/nice", "-n", "15"};
        std::vector<std::string> inner{reader.python.string(), "-s"};
        inner.insert(inner.end(), args.begin(), args.end());
        const auto boxed = ai::sandboxedArgv(take.path / "sandbox.sb", inner);
        argv.insert(argv.end(), boxed.begin(), boxed.end());
        return argv;
    };
    const auto in = [&](const char* name) { return (take.path / name).string(); };
    const std::chrono::seconds limit{600 + static_cast<long>(length * 600.0)};
    const auto step = [&](std::vector<std::string> args) {
        return runProcess(python(std::move(args)), env, take.path, ai::RunProcesses{.mark = box.runMark}, limit, cancelled, [&](const std::string& line) {
            if (line.starts_with("@@ ")) {
                const double f = std::strtod(line.c_str() + 3, nullptr);
                progress(0.12 + 0.86 * std::clamp(f, 0.0, 1.0), "reading the body");
            }
        });
    };
    const auto judged = [&](const Ended& e) -> std::string {
        if (!e.error.empty()) {
            return fmt::format("the reader could not start: {}", e.error);
        }
        if (e.timedOut) {
            return "the reader took far too long and was stopped";
        }
        if (e.code != 0) {
            const std::string words = lastWords(e.log);
            return fmt::format("the reader failed{}{}", words.empty() ? "" : ": ", words);
        }
        return {};
    };
    progress(0.12, "starting the reader");
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{in("read_take.py"), reader.weights.string(), reader.body.string(), in("take.mp4"), in("people.json"), in("joints.npz")},
          std::vector<std::string>{in("to_bvh.py"), in("joints.npz"), in("motion.bvh")}}) {
        const Ended e = step(args);
        if (e.cancelled || stopped()) {
            return stop();
        }
        if (const std::string why = judged(e); !why.empty()) {
            return no(why);
        }
    }
    std::ifstream bvh(take.path / "motion.bvh", std::ios::binary);
    std::ostringstream text;
    text << bvh.rdbuf();
    out.bvh = text.str();
    if (!out.bvh.starts_with("HIERARCHY")) {
        return no("the reader finished without a motion");
    }
    out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    rememberRate(request.cache, length, out.seconds);
    progress(1.0, "read");
    return out;
}

} // namespace avgen::footage
