#pragma once

// The machine-level GPU lock, in-process (ADR-2159, Engine API stage S6; owner decision 2).
//
// `tools/gpu-lock.sh` serialises every piece of GPU work on this machine: two jobs on one device corrupt each
// other's measurements (measured; the script's header has the cases). An `avgen serve` render is GPU work, so the
// EngineHost takes the SAME lock itself, per job, rather than trusting every caller to have wrapped it. This file
// is the script's protocol in C++, so the two interoperate in both directions:
//
//   - The lock is a DIRECTORY, `${TMPDIR:-/tmp}/avgen-gpu.lock`, taken with `mkdir` (atomic on every filesystem
//     here). The path is computed from the environment at each acquire, never from the source tree, so a packaged
//     build (stage S7) takes the same lock an agent's script does.
//   - The winner writes its pid WHOLE: to `pid.<pid>`, then renamed to `pid`, so a waiter never reads a half-written
//     file. It writes `holder` (AVGEN_AGENT, or "avgen-<pid>").
//   - A waiter that finds a `pid` naming a dead process reclaims the lock -- only if the file still names that pid
//     when it removes it, so two waiters cannot both reclaim. A lock with no `pid` is a winner between its `mkdir`
//     and its write, or one that died there: it is reclaimed once its directory is older than 30 s.
//   - A holder releases only its own lock: the directory is removed while `pid` still names this process.
//
// One difference from the script, in the safe direction: `kill -0` fails with EPERM for a live process of another
// user, and the script reads that as dead. Here EPERM is alive.
//
// **Held by an ancestor.** The GPU suites, and an agent's own `gpu-lock.sh avgen serve ...`, run us UNDER the
// script, whose `pid` is the wrapper's own shell -- our parent or further up -- and which exports nothing to its
// child. An acquire that waited for that lock would wait forever on the lock its own parent holds. So a lock whose
// pid is this process or one of its ancestors counts as held for us: `tryAcquire` answers `HeldByAncestor`, and
// neither creates nor removes anything.
//
// **The queue (ADR-2300).** The script makes waiters take a numbered ticket in `${TMPDIR:-/tmp}/avgen-gpu.queue/` (the
// lock directory's sibling) and try the lock only while theirs is head. This lock joins that queue under names a
// phase-1 copy of the script never reads (its filter is `^[0-9]{10}$`): `NNNNNNNNNN.e` for a Normal waiter,
// `NNNNNNNNNN.i` for an Interactive one, numbered in the one space every kind shares (above every ticket there). Head
// is the lowest live `.i`, else the lowest live plain or `.e` ticket. A plain ticket is live while its pid is a
// `gpu-lock` process; a `.e`/`.i` one while its pid is alive and its command line contains `avgen`. A dead or
// recycled one is pruned by whoever finds it (only while its `pid` still names that process); a pid-less one once
// older than the grace.
//   - A newcomer with someone live ahead of it in the queue, or whose one attempt finds the lock busy, takes a ticket
//     and answers Busy. From then on it tries the `mkdir` only while its ticket is head.
//   - Acquired drops the ticket; so do `release()`, `cancel()` and the destructor. HeldByAncestor takes none.
//   - Priority is the caller's, in code: only the show hold (EngineHost::updateShow) is Interactive. Interactive goes
//     ahead of queued normal tickets and behind earlier interactive ones; it never pre-empts a holder. Nothing reads
//     the environment for it.
//
// Held per job, released between jobs; an idle host holds nothing. Thread: whichever thread owns the object.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace avgen::api {

enum class GpuLockAttempt : std::uint8_t {
    Acquired,       // this process made the directory and owns it
    HeldByAncestor, // the lock's pid is this process or an ancestor: it is ours already
    Busy,           // another live process holds it
};
[[nodiscard]] const char* gpuLockAttemptName(GpuLockAttempt attempt);

struct GpuLockHolder {
    long pid = 0;          // 0 when the directory has no pid yet
    std::string holder;    // the `holder` file, when there is one
};

class GpuLock {
public:
    // A pid-less lock (or ticket) older than this is reclaimed (the script's UNOWNED_GRACE).
    static constexpr int kUnownedGraceSeconds = 30;

    // Which lane a ticket takes (ADR-2300). Interactive is the show hold's alone.
    enum class Priority : std::uint8_t { Normal, Interactive };

    // `dir` empty: `defaultPath()` at each acquire (TMPDIR is read then, not now).
    explicit GpuLock(std::filesystem::path dir = {}, std::string holderName = {}, Priority priority = Priority::Normal);
    ~GpuLock(); // releases what it owns
    GpuLock(const GpuLock&) = delete;
    GpuLock& operator=(const GpuLock&) = delete;

    // `${TMPDIR:-/tmp}/avgen-gpu.lock`, exactly the script's.
    [[nodiscard]] static std::filesystem::path defaultPath();
    // AVGEN_AGENT, or "avgen-<pid>": what `holder` says (the script writes AVGEN_AGENT or its folder's name).
    [[nodiscard]] static std::string defaultHolder();

    // One round of the script's loop, without sleeping: make the directory, or reclaim a stale one and make it,
    // or report who holds it. Idempotent while held.
    [[nodiscard]] GpuLockAttempt tryAcquire();
    // Removes the directory if it is ours (its pid is this process), and the ticket if there is one. An ancestor's
    // lock is left alone.
    void release();
    // Leaves the queue: drops the ticket, if any, and nothing else (a waiter that stops waiting).
    void cancel();
    // The lane from the next ticket on. A change drops a ticket taken in the other lane (it goes to the back).
    void setPriority(Priority priority);
    [[nodiscard]] Priority priority() const { return priority_; }
    // ADR-2167: what `holder` says from now on; rewritten in place when the directory is ours (a show taking over a
    // lock its job already held, and handing it back).
    void setHolderName(std::string name);

    [[nodiscard]] bool held() const { return owned_ || ancestor_; }
    [[nodiscard]] bool ownsDirectory() const { return owned_; }
    [[nodiscard]] bool heldByAncestor() const { return ancestor_; }
    // The directory the last acquire used.
    [[nodiscard]] const std::filesystem::path& path() const { return used_; }
    // Who held it at the last Busy (or HeldByAncestor) answer; while the lock is free but a ticket is ahead of
    // ours, that ticket's pid and "queued: <holder>".
    [[nodiscard]] const std::optional<GpuLockHolder>& lastHolder() const { return lastHolder_; }
    // This waiter's ticket directory, empty when it has none.
    [[nodiscard]] const std::filesystem::path& ticket() const { return ticket_; }
    // `<lock's parent>/avgen-gpu.queue`: the script's queue for the script's lock, a private one beside a private lock.
    [[nodiscard]] static std::filesystem::path queuePathFor(const std::filesystem::path& lockDir);

private:
    [[nodiscard]] std::filesystem::path target() const;
    [[nodiscard]] bool make(const std::filesystem::path& dir);
    [[nodiscard]] GpuLockAttempt attempt(const std::filesystem::path& dir);
    [[nodiscard]] bool ancestorHolds(const std::filesystem::path& dir);
    void takeTicket(const std::filesystem::path& queue);
    void dropTicket();

    std::filesystem::path dir_;
    std::filesystem::path used_;
    std::string holderName_;
    Priority priority_ = Priority::Normal;
    std::filesystem::path ticket_;
    bool owned_ = false;
    bool ancestor_ = false;
    std::optional<GpuLockHolder> lastHolder_;
};

// The parent of `pid` (0 when it cannot be read: no such process).
[[nodiscard]] long parentPid(long pid);
// `pid` is this process or one of its ancestors.
[[nodiscard]] bool isSelfOrAncestor(long pid);
// `kill(pid, 0)` succeeds, or fails with EPERM (alive, another user's).
[[nodiscard]] bool processAlive(long pid);
// The pid in `<dir>/pid`, or nothing when the file is absent, empty or not a number.
[[nodiscard]] std::optional<long> readLockPid(const std::filesystem::path& dir);
// The process's command line, its arguments joined by spaces (`ps -o command=`), or nothing when it cannot be read (no
// such process, a zombie, another user's).
[[nodiscard]] std::optional<std::string> processCommand(long pid);

// ---- the ticket queue (ADR-2300), as tools/gpu-lock.sh reads it ----------------------------------------------------

enum class GpuTicketKind : std::uint8_t {
    Script,      // NNNNNNNNNN: a tools/gpu-lock.sh waiter
    Engine,      // NNNNNNNNNN.e: a Normal GpuLock
    Interactive, // NNNNNNNNNN.i: an Interactive GpuLock (a show)
};
struct GpuTicket {
    std::filesystem::path path;
    std::uint64_t number = 0;
    GpuTicketKind kind = GpuTicketKind::Script;
};
// A queue entry's name parsed, or nothing for a name that is not a ticket.
[[nodiscard]] std::optional<GpuTicket> parseGpuTicket(const std::filesystem::path& path);
// The live tickets' heads, pruning dead, recycled and long pid-less tickets on the way: the lowest live interactive
// ticket and the lowest live plain-or-engine one.
struct GpuQueueHeads {
    std::optional<GpuTicket> interactive;
    std::optional<GpuTicket> normal;
    // Who is served next: an interactive ticket before any other.
    [[nodiscard]] const std::optional<GpuTicket>& head() const { return interactive ? interactive : normal; }
};
[[nodiscard]] GpuQueueHeads scanGpuQueue(const std::filesystem::path& queue);

} // namespace avgen::api
