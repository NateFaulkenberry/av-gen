#include "api/gpu_lock.hpp"

#include "core/log.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <system_error>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace avgen::api {

namespace fs = std::filesystem;

const char* gpuLockAttemptName(GpuLockAttempt attempt) {
    switch (attempt) {
    case GpuLockAttempt::Acquired: return "acquired";
    case GpuLockAttempt::HeldByAncestor: return "held-by-ancestor";
    case GpuLockAttempt::Busy: return "busy";
    }
    return "busy";
}

long parentPid(long pid) {
    if (pid <= 0) {
        return 0;
    }
#if defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    struct kinfo_proc info {};
    std::size_t size = sizeof info;
    if (::sysctl(mib, 4, &info, &size, nullptr, 0) != 0 || size == 0) {
        return 0;
    }
    return static_cast<long>(info.kp_eproc.e_ppid);
#else
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string text((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    // "<pid> (<comm>) <state> <ppid> ...": comm may hold spaces and parentheses, so parse after the LAST ')'.
    const auto close = text.rfind(')');
    if (close == std::string::npos) {
        return 0;
    }
    std::istringstream rest(text.substr(close + 1));
    std::string state;
    long ppid = 0;
    rest >> state >> ppid;
    return ppid;
#endif
}

bool isSelfOrAncestor(long pid) {
    if (pid <= 0) {
        return false;
    }
    long p = static_cast<long>(::getpid());
    // launchd/init is everyone's ancestor and never a lock holder worth honouring; the walk stops above it.
    for (int depth = 0; depth < 64 && p > 1; ++depth) {
        if (p == pid) {
            return true;
        }
        p = parentPid(p);
    }
    return false;
}

bool processAlive(long pid) {
    if (pid <= 0) {
        return false;
    }
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }
    return errno == EPERM;
}

std::optional<long> readLockPid(const fs::path& dir) {
    std::ifstream in(dir / "pid");
    if (!in) {
        return std::nullopt;
    }
    std::string text;
    std::getline(in, text);
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return std::nullopt;
    }
    char* end = nullptr;
    const long pid = std::strtol(text.c_str() + first, &end, 10);
    if (end == text.c_str() + first || pid <= 0) {
        return std::nullopt;
    }
    return pid;
}

std::optional<std::string> processCommand(long pid) {
    if (pid <= 0) {
        return std::nullopt;
    }
#if defined(__APPLE__)
    int argmaxMib[2] = {CTL_KERN, KERN_ARGMAX};
    int argmax = 0;
    std::size_t argmaxSize = sizeof argmax;
    if (::sysctl(argmaxMib, 2, &argmax, &argmaxSize, nullptr, 0) != 0 || argmax <= 0) {
        return std::nullopt;
    }
    std::vector<char> buf(static_cast<std::size_t>(argmax));
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, static_cast<int>(pid)};
    std::size_t size = buf.size();
    if (::sysctl(mib, 3, buf.data(), &size, nullptr, 0) != 0 || size <= sizeof(int)) {
        return std::nullopt;
    }
    // argc, the executable's path, NUL padding, then argv[0..argc).
    int argc = 0;
    std::memcpy(&argc, buf.data(), sizeof argc);
    std::size_t p = sizeof argc;
    while (p < size && buf[p] != '\0') {
        ++p;
    }
    while (p < size && buf[p] == '\0') {
        ++p;
    }
    std::string out;
    for (int i = 0; i < argc && p < size; ++i) {
        const std::size_t end = static_cast<std::size_t>(
            std::find(buf.begin() + static_cast<std::ptrdiff_t>(p), buf.begin() + static_cast<std::ptrdiff_t>(size),
                      '\0') -
            buf.begin());
        if (!out.empty()) {
            out += ' ';
        }
        out.append(buf.data() + p, end - p);
        p = end + 1;
    }
    if (out.empty()) {
        return std::nullopt;
    }
    return out;
#else
    std::ifstream in("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!text.empty() && text.back() == '\0') {
        text.pop_back();
    }
    if (text.empty()) {
        return std::nullopt;
    }
    std::replace(text.begin(), text.end(), '\0', ' ');
    return text;
#endif
}

namespace {

std::string readHolder(const fs::path& dir) {
    std::ifstream in(dir / "holder");
    std::string text;
    std::getline(in, text);
    return text;
}

// Seconds since the directory was last modified (the script's `stat -f %m`), or -1.
long ageSeconds(const fs::path& dir) {
    struct stat st {};
    if (::stat(dir.c_str(), &st) != 0) {
        return -1;
    }
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    return static_cast<long>(now - st.st_mtime);
}

// A ticket's pid is live while it is the process the ticket says it is: a `gpu-lock` script for a plain ticket, an
// avgen binary (avgen, Studio, the test binaries) for `.e`/`.i`. A recycled pid must not stall the queue.
bool ticketAlive(GpuTicketKind kind, long pid) {
    if (pid == static_cast<long>(::getpid())) {
        return true; // our own: alive, and nobody else's
    }
    if (!processAlive(pid)) {
        return false;
    }
    const std::optional<std::string> command = processCommand(pid);
    if (!command) {
        return false; // the script's `ps -o command=` reads nothing for it either
    }
    return command->find(kind == GpuTicketKind::Script ? "gpu-lock" : "avgen") != std::string::npos;
}

const char* ticketSuffix(GpuLock::Priority priority) { return priority == GpuLock::Priority::Interactive ? ".i" : ".e"; }

} // namespace

std::optional<GpuTicket> parseGpuTicket(const fs::path& path) {
    const std::string name = path.filename().string();
    if (name.size() != 10 && name.size() != 12) {
        return std::nullopt;
    }
    if (!std::all_of(name.begin(), name.begin() + 10, [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    GpuTicket t;
    t.path = path;
    t.number = std::stoull(name.substr(0, 10));
    if (name.size() == 12) {
        if (name[10] != '.' || (name[11] != 'e' && name[11] != 'i')) {
            return std::nullopt;
        }
        t.kind = name[11] == 'e' ? GpuTicketKind::Engine : GpuTicketKind::Interactive;
    }
    return t;
}

namespace {

// Every ticket in the queue, in the script's order: by name (`LC_ALL=C sort`), which is number order, a plain ticket
// before a `.e` or `.i` of the same number.
std::vector<GpuTicket> listTickets(const fs::path& queue) {
    std::vector<GpuTicket> out;
    std::error_code ec;
    for (fs::directory_iterator it(queue, ec), end; !ec && it != end; it.increment(ec)) {
        if (auto t = parseGpuTicket(it->path())) {
            out.push_back(std::move(*t));
        }
    }
    std::sort(out.begin(), out.end(),
              [](const GpuTicket& a, const GpuTicket& b) { return a.path.filename() < b.path.filename(); });
    return out;
}

} // namespace

GpuQueueHeads scanGpuQueue(const fs::path& queue) {
    GpuQueueHeads heads;
    for (const GpuTicket& t : listTickets(queue)) {
        bool live = false;
        std::error_code ec;
        if (const std::optional<long> pid = readLockPid(t.path)) {
            live = ticketAlive(t.kind, *pid);
            if (!live && readLockPid(t.path) == pid) {
                fs::remove_all(t.path, ec); // dead or recycled: only the ticket that pid still names
            }
        } else if (fs::is_directory(t.path, ec)) {
            // No pid: a newcomer between its mkdir and its pid, or one that died there. Only time tells.
            live = ageSeconds(t.path) <= GpuLock::kUnownedGraceSeconds;
            if (!live) {
                fs::remove_all(t.path, ec);
            }
        }
        if (!live) {
            continue;
        }
        if (t.kind == GpuTicketKind::Interactive) {
            heads.interactive = t;
            break; // nothing after the first interactive ticket can be head
        }
        if (!heads.normal) {
            heads.normal = t;
        }
    }
    return heads;
}

GpuLock::GpuLock(fs::path dir, std::string holderName, Priority priority)
    : dir_(std::move(dir)), holderName_(std::move(holderName)), priority_(priority) {
    if (holderName_.empty()) {
        holderName_ = defaultHolder();
    }
}

GpuLock::~GpuLock() { release(); }

fs::path GpuLock::queuePathFor(const fs::path& lockDir) { return lockDir.parent_path() / "avgen-gpu.queue"; }

fs::path GpuLock::defaultPath() {
    const char* tmp = std::getenv("TMPDIR");
    const fs::path base = (tmp != nullptr && tmp[0] != '\0') ? fs::path(tmp) : fs::path("/tmp");
    return base / "avgen-gpu.lock";
}

std::string GpuLock::defaultHolder() {
    const char* agent = std::getenv("AVGEN_AGENT");
    if (agent != nullptr && agent[0] != '\0') {
        return agent;
    }
    return "avgen-" + std::to_string(static_cast<long long>(::getpid()));
}

fs::path GpuLock::target() const { return dir_.empty() ? defaultPath() : dir_; }

bool GpuLock::make(const fs::path& dir) {
    if (::mkdir(dir.c_str(), 0777) != 0) {
        return false;
    }
    // The pid arrives whole, by rename, as the script's `echo $$ > pid.$$ && mv pid.$$ pid` does.
    const std::string self = std::to_string(static_cast<long long>(::getpid()));
    const fs::path partial = dir / ("pid." + self);
    {
        std::ofstream out(partial);
        out << self << "\n";
    }
    std::error_code ec;
    fs::rename(partial, dir / "pid", ec);
    {
        std::ofstream out(dir / "holder");
        out << holderName_ << "\n";
    }
    owned_ = true;
    ancestor_ = false;
    lastHolder_.reset();
    return true;
}

GpuLockAttempt GpuLock::tryAcquire() {
    if (owned_) {
        return GpuLockAttempt::Acquired;
    }
    const fs::path dir = target();
    used_ = dir;
    const fs::path queue = queuePathFor(dir);
    if (ticket_.empty()) {
        // A newcomer. The wrapper that started us holds it: ours, no ticket (we must never queue behind our parent).
        if (ancestorHolds(dir)) {
            return GpuLockAttempt::HeldByAncestor;
        }
        // Somebody live is queued ahead of a newcomer in this lane: join the queue without racing them.
        const GpuQueueHeads heads = scanGpuQueue(queue);
        const std::optional<GpuTicket>& ahead = priority_ == Priority::Interactive ? heads.interactive : heads.head();
        if (!ahead) {
            const GpuLockAttempt a = attempt(dir);
            if (a != GpuLockAttempt::Busy) {
                return a;
            }
        } else {
            const std::optional<long> pid = readLockPid(dir);
            if (pid && processAlive(*pid)) {
                lastHolder_ = GpuLockHolder{*pid, readHolder(dir)};
            } else {
                lastHolder_ = GpuLockHolder{readLockPid(ahead->path).value_or(0), "queued: " + readHolder(ahead->path)};
            }
        }
        takeTicket(queue);
        return GpuLockAttempt::Busy;
    }
    std::error_code ec;
    if (!fs::is_directory(ticket_, ec)) {
        // Somebody pruned it (they could not read us as alive). Back of the queue rather than no place at all.
        log::warn("gpu-lock: ticket {} was removed while waiting; taking a new one", ticket_.string());
        ticket_.clear();
        takeTicket(queue);
    }
    const GpuQueueHeads heads = scanGpuQueue(queue);
    if (!heads.head() || heads.head()->path != ticket_) {
        // Not our turn: no attempt. Only who holds it, for the caller's message.
        if (ancestorHolds(dir)) {
            return GpuLockAttempt::HeldByAncestor;
        }
        const std::optional<long> pid = readLockPid(dir);
        if (pid && processAlive(*pid)) {
            lastHolder_ = GpuLockHolder{*pid, readHolder(dir)};
        } else if (heads.head()) {
            lastHolder_ = GpuLockHolder{readLockPid(heads.head()->path).value_or(0),
                                        "queued: " + readHolder(heads.head()->path)};
        }
        return GpuLockAttempt::Busy;
    }
    const GpuLockAttempt a = attempt(dir);
    if (a != GpuLockAttempt::Busy) {
        dropTicket();
    }
    return a;
}

bool GpuLock::ancestorHolds(const fs::path& dir) {
    const std::optional<long> pid = readLockPid(dir);
    if (!pid || !isSelfOrAncestor(*pid)) {
        return false;
    }
    ancestor_ = true;
    lastHolder_ = GpuLockHolder{*pid, readHolder(dir)};
    dropTicket();
    return true;
}

void GpuLock::takeTicket(const fs::path& queue) {
    std::error_code ec;
    fs::create_directories(queue, ec);
    std::uint64_t last = 0;
    for (const GpuTicket& t : listTickets(queue)) {
        last = std::max(last, t.number);
    }
    const std::string self = std::to_string(static_cast<long long>(::getpid()));
    // The next number above every ticket of every kind; a number another kind already has is skipped.
    for (std::uint64_t n = last + 1, tries = 0; tries < 1000; ++n, ++tries) {
        const std::string number = fmt::format("{:010d}", n);
        if (fs::exists(queue / number, ec) || fs::exists(queue / (number + ".e"), ec) ||
            fs::exists(queue / (number + ".i"), ec)) {
            continue;
        }
        const fs::path dir = queue / (number + ticketSuffix(priority_));
        if (::mkdir(dir.c_str(), 0777) != 0) {
            continue;
        }
        ticket_ = dir; // ADR-2325: the mkdir is the claim; it is ours from here, before its pid is written
        std::ofstream(dir / "holder") << holderName_ << "\n";
        std::ofstream(dir / "since") << std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()) << "\n";
        // The pid arrives whole, by rename, as the script's does.
        const fs::path partial = dir / ("pid." + self);
        {
            std::ofstream out(partial);
            out << self << "\n";
        }
        fs::rename(partial, dir / "pid", ec);
        return;
    }
    log::warn("gpu-lock: could not take a ticket in {}; waiting without one", queue.string());
}

void GpuLock::dropTicket() {
    if (ticket_.empty()) {
        return;
    }
    // Only while it still names us, or names nobody yet (ADR-2325: we claimed it with our mkdir and stopped before
    // writing the pid). A ticket naming another pid -- one somebody pruned and reused -- is theirs.
    const std::optional<long> pid = readLockPid(ticket_);
    if (!pid || *pid == static_cast<long>(::getpid())) {
        std::error_code ec;
        fs::remove_all(ticket_, ec);
    }
    ticket_.clear();
}

void GpuLock::cancel() { dropTicket(); }

void GpuLock::setPriority(Priority priority) {
    if (priority == priority_) {
        return;
    }
    priority_ = priority;
    dropTicket(); // a ticket in the other lane is not this lane's place
}

GpuLockAttempt GpuLock::attempt(const fs::path& dir) {
    // A few rounds: a reclaim is followed by a fresh mkdir, which another waiter may win.
    for (int round = 0; round < 4; ++round) {
        if (make(dir)) {
            return GpuLockAttempt::Acquired;
        }
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
            if (fs::exists(dir, ec)) {
                // Something that is not a directory sits on the path: nobody can take the lock. Report it as held,
                // so the job waits (and times out with a message) rather than spinning.
                log::warn("gpu-lock: '{}' exists and is not a directory", dir.string());
                lastHolder_ = GpuLockHolder{0, "(not a directory)"};
                return GpuLockAttempt::Busy;
            }
            continue; // released between our mkdir and our look: try again
        }
        const std::optional<long> pid = readLockPid(dir);
        if (pid) {
            if (isSelfOrAncestor(*pid)) {
                ancestor_ = true;
                lastHolder_ = GpuLockHolder{*pid, readHolder(dir)};
                return GpuLockAttempt::HeldByAncestor;
            }
            if (!processAlive(*pid)) {
                // The holder died without releasing. Reclaim the lock THAT pid owns, not one another waiter
                // reclaimed since.
                if (readLockPid(dir) == pid) {
                    log::warn("gpu-lock: stale lock from pid {}, reclaiming", *pid);
                    fs::remove_all(dir, ec);
                }
                continue;
            }
            lastHolder_ = GpuLockHolder{*pid, readHolder(dir)};
            return GpuLockAttempt::Busy;
        }
        // No pid: a winner between its mkdir and its first write, or one that died there. Only time tells.
        const long age = ageSeconds(dir);
        if (age > kUnownedGraceSeconds) {
            log::warn("gpu-lock: a lock with no pid for {}s, reclaiming", age);
            fs::remove_all(dir, ec);
            continue;
        }
        lastHolder_ = GpuLockHolder{0, readHolder(dir)};
        return GpuLockAttempt::Busy;
    }
    return GpuLockAttempt::Busy;
}

void GpuLock::setHolderName(std::string name) {
    if (name.empty() || name == holderName_) {
        return;
    }
    holderName_ = std::move(name);
    if (owned_ && readLockPid(used_) == static_cast<long>(::getpid())) {
        std::ofstream out(used_ / "holder");
        out << holderName_ << "\n";
    }
    if (!ticket_.empty() && readLockPid(ticket_) == static_cast<long>(::getpid())) {
        std::ofstream out(ticket_ / "holder");
        out << holderName_ << "\n";
    }
}

void GpuLock::release() {
    dropTicket();
    ancestor_ = false;
    if (!owned_) {
        return;
    }
    owned_ = false;
    // Only while `pid` is still ours: a lock somebody reclaimed from us (we looked dead) is theirs now.
    if (readLockPid(used_) == static_cast<long>(::getpid())) {
        std::error_code ec;
        fs::remove_all(used_, ec);
    }
}

} // namespace avgen::api
