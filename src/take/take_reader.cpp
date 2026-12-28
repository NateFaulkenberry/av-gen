#include "take/take_reader.hpp"

#include "take/wav_file.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <fstream>
#include <iterator>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace avgen::take {

namespace {

Result<TakeHeader> readHeader(const std::filesystem::path& dir) {
    std::ifstream f(dir / kHeaderFile, std::ios::binary);
    if (!f) {
        return fail("there is no take here");
    }
    const nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded()) {
        return fail("the take's description is damaged");
    }
    return headerFromJson(j);
}

std::string readText(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void parseEvents(const std::string& text, Take& take) {
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            break; // a line without its newline was never finished
        }
        if (auto e = eventFromLine(std::string_view(text).substr(at, end - at))) {
            take.events.push_back(*e);
        } else {
            ++take.badLines;
        }
        at = end + 1;
    }
}

bool finished(const TakeHeader& header) {
    return header.state == "complete" || header.state == "recovered";
}

// Holds the recorder's lock for as long as it lives; `held` false when a recorder has it.
struct LogLock {
    explicit LogLock(const std::filesystem::path& path) {
#if defined(__unix__) || defined(__APPLE__)
        fd = ::open(path.string().c_str(), O_RDWR);
        held = fd < 0 || ::flock(fd, LOCK_EX | LOCK_NB) == 0;
#else
        (void)path;
#endif
    }
    ~LogLock() {
#if defined(__unix__) || defined(__APPLE__)
        if (fd >= 0) {
            ::close(fd);
        }
#endif
    }
    LogLock(const LogLock&) = delete;
    LogLock& operator=(const LogLock&) = delete;
    int fd = -1;
    bool held = true;
};

} // namespace

Result<Take> loadTake(const std::filesystem::path& takeDir) {
    auto header = readHeader(takeDir);
    if (!header) {
        return std::unexpected(header.error());
    }
    if (!finished(*header)) {
        return fail("the take '{}' was not finished; it can be recovered", header->name);
    }
    Take take;
    take.directory = takeDir;
    take.header = std::move(*header);
    parseEvents(readText(takeDir / kEventsFile), take);
    if (take.header.hasAudio()) {
        WavReader wav;
        if (auto r = wav.open(takeDir / kAudioFile); !r) {
            return std::unexpected(r.error());
        }
        if (wav.sampleRate() != take.header.sampleRate || wav.channels() != take.header.channels ||
            wav.frames() < take.header.frames) {
            return fail("the take '{}' has audio that does not match its description", take.header.name);
        }
    }
    return take;
}

Result<Take> recoverTake(const std::filesystem::path& takeDir) {
    auto header = readHeader(takeDir);
    if (!header) {
        return std::unexpected(header.error());
    }
    if (finished(*header)) {
        return loadTake(takeDir);
    }
    const std::filesystem::path log = takeDir / kEventsFile;
    const LogLock lock(log);
    if (!lock.held) {
        return fail("the take '{}' is still being recorded", header->name);
    }
    const std::string text = readText(log);
    const std::size_t lastNewline = text.rfind('\n');
    const std::size_t keep = lastNewline == std::string::npos ? 0 : lastNewline + 1;
    if (keep != text.size()) {
        std::error_code ec;
        std::filesystem::resize_file(log, keep, ec);
        if (ec) {
            return fail("cannot repair the take's event log");
        }
    }
    if (header->hasAudio()) {
        auto frames = repairWav(takeDir / kAudioFile);
        if (!frames) {
            return std::unexpected(frames.error());
        }
        header->frames = *frames;
    }
    Take parsed;
    parseEvents(text, parsed);
    header->events = parsed.events.size();
    if (header->endHostNs == 0) {
        for (const TakeEvent& e : parsed.events) {
            header->endHostNs = std::max(header->endHostNs, e.hostNs);
        }
    }
    header->state = "recovered";
    if (auto r = writeHeader(takeDir, *header); !r) {
        return std::unexpected(r.error());
    }
    return loadTake(takeDir);
}

std::vector<TakeSummary> listTakes(const std::filesystem::path& takesDir) {
    std::vector<TakeSummary> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(takesDir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) {
            continue;
        }
        if (auto header = readHeader(it->path())) {
            out.push_back({it->path().filename().string(), header->state, header->seconds(), header->hasAudio()});
        }
    }
    std::sort(out.begin(), out.end(), [](const TakeSummary& a, const TakeSummary& b) { return a.name < b.name; });
    return out;
}

bool takeBeingRecorded(const std::filesystem::path& takeDir) {
    const LogLock lock(takeDir / kEventsFile);
    return !lock.held;
}

void recoverCutTakes(const std::filesystem::path& takesDir) {
    for (const TakeSummary& take : listTakes(takesDir)) {
        if (take.state != "complete" && take.state != "recovered") {
            (void)recoverTake(takesDir / take.name); // one still being recorded is refused, and left
        }
    }
}

Result<std::filesystem::path> renameTake(const std::filesystem::path& takeDir, const std::string& name) {
    if (!validTakeName(name)) {
        return fail("a take's name uses letters, numbers, spaces, - and _, up to 64 characters");
    }
    auto header = readHeader(takeDir);
    if (!header) {
        return std::unexpected(header.error());
    }
    if (takeBeingRecorded(takeDir)) {
        return fail("the take is being recorded");
    }
    const std::filesystem::path to = takeDir.parent_path() / name;
    if (to == takeDir) {
        return to;
    }
    std::error_code ec;
    // A change of case alone names the same folder on this disk.
    if (std::filesystem::exists(to, ec) && !std::filesystem::equivalent(to, takeDir, ec)) {
        return fail("there is already a take called '{}'", name);
    }
    std::filesystem::rename(takeDir, to, ec);
    if (ec) {
        return fail("the take could not be renamed: {}", ec.message());
    }
    header->name = name;
    if (auto r = writeHeader(to, *header); !r) {
        return std::unexpected(r.error());
    }
    return to;
}

Result<void> trashTake(const std::filesystem::path& takeDir,
                       const std::function<Result<void>(const std::filesystem::path&)>& trash) {
    if (auto header = readHeader(takeDir); !header) {
        return std::unexpected(header.error());
    }
    if (takeBeingRecorded(takeDir)) {
        return fail("the take is being recorded");
    }
    if (!trash) {
        return fail("this computer has no Trash to move it to");
    }
    return trash(takeDir);
}

std::string takeTimeText(double seconds) {
    const auto s = static_cast<long long>(std::max(0.0, seconds));
    if (s >= 3600) {
        return fmt::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60);
    }
    return fmt::format("{}:{:02}", s / 60, s % 60);
}

} // namespace avgen::take
