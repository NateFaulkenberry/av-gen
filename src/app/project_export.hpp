#pragma once

// ADR-3413: Export for sharing. A copy of the open project, as it is now, in one package that opens anywhere: the project, its
// scene and every file they use, without what was only the work on it (chats, renders on the way, notes, history, reports,
// unused files) and without a path of this Mac.
//
//   prepare()   the main thread: the project as it is, unsaved changes included, written to a scratch file. Nothing of the
//               session changes.
//   run()       everything else, with an engine of its own. Studio and the tool run it in a second process of this program
//               (Exporter), so that Studio keeps its frame rate and its GPU; `avgen --export-project` runs it as it is.
//
// The copy is made in a hidden folder beside its place, opened from there to prove it, and only then given its name.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::app {
class Engine;
}

namespace avgen::app::exporting {

// What a person can add. All off, every time.
struct Boxes {
    bool sources = false;    // the Blender and Houdini files the used models were made in
    bool videos = false;     // the videos in renders/
    bool recordings = false; // takes/
    friend bool operator==(const Boxes&, const Boxes&) = default;
};

struct Order {
    std::filesystem::path snapshot; // the project document to export
    std::filesystem::path project;  // the project file it is of; empty: never saved
    std::filesystem::path target;   // <place>/<Name>.avgen
    bool replace = false;           // what is at `target` may go
    Boxes boxes;

    [[nodiscard]] nlohmann::json toJson() const;
    [[nodiscard]] static Result<Order> fromJson(const nlohmann::json& doc);
};

struct Report {
    std::filesystem::path item;
    std::uint64_t bytes = 0;
    std::size_t files = 0;
    std::vector<std::string> leftOut;       // in words
    std::vector<std::string> withoutSource; // with `sources`: the models whose source was not found

    [[nodiscard]] nlohmann::json toJson() const;
    [[nodiscard]] static Report fromJson(const nlohmann::json& doc);
};

// 0..1, and what is being done.
using Progress = std::function<void(double, const std::string&)>;

struct Hooks {
    Progress progress;
    const std::atomic<bool>* stop = nullptr;
    std::function<Result<void>()> beforePlaceForTest; // the old item is aside, the new one not yet in its place
};

// Why the copy cannot go there; empty when it can. Says nothing about an item that is there already.
[[nodiscard]] std::string placeProblem(const std::filesystem::path& target, const std::filesystem::path& project);
// `target` when nothing is there, else the first `Name 2.avgen`, ... that is free.
[[nodiscard]] std::filesystem::path freePlace(const std::filesystem::path& target);
// `<beside the project>/<Name> (shared).avgen`; empty for a project that was never saved.
[[nodiscard]] std::filesystem::path defaultPlace(const std::filesystem::path& project);

// A folder of its own for prepare(), in the system's temporary place; gone with the object.
class Scratch {
public:
    static Result<std::shared_ptr<Scratch>> make();
    explicit Scratch(std::filesystem::path folder) : folder_(std::move(folder)) {}
    ~Scratch();
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    [[nodiscard]] const std::filesystem::path& folder() const { return folder_; }

private:
    std::filesystem::path folder_;
};
// The project as it is now, written into `scratch`.
[[nodiscard]] Result<Order> prepare(Engine& engine, const std::filesystem::path& target, const Boxes& boxes, bool replace,
                                    const std::filesystem::path& scratch);
[[nodiscard]] Result<Report> run(const Order& order, const Hooks& hooks = {});
// "stopped": what run() fails with after a stop.
inline constexpr const char* kStopped = "The export was stopped. Nothing was written.";

// Hidden folders beside `target` that an export left when its program was ended. Only one with this mark in it, whose
// program no longer runs, is removed.
std::size_t clearLeftovers(const std::filesystem::path& folder);
inline constexpr const char* kHiddenPrefix = ".avgen-export-";
inline constexpr const char* kMarkFile = ".avgen-export.json";
// The mark of an export run by the process `pid`.
[[nodiscard]] nlohmann::json markFor(long pid);

// A string with every full path in it cut to the file's name; `projectFolder`'s own files keep their place in it.
[[nodiscard]] std::string withoutFullPaths(std::string text, const std::filesystem::path& projectFolder);

// ---- what the sheet shows before anything is made

struct Used { // gathered on the main thread
    std::filesystem::path project; // the project file
    std::vector<std::filesystem::path> files;
};
[[nodiscard]] Used usedFiles(Engine& engine);
struct Line {
    std::string what; // "3 models"
    std::uint64_t bytes = 0;
};
struct Contents {
    std::vector<Line> lines; // always in
    Line sources, videos, recordings; // empty `what`: there are none
    std::vector<std::string> withoutSource;
    [[nodiscard]] std::uint64_t total(const Boxes& boxes) const;
};
// Reads the disk. Sources are only looked for with that box on.
[[nodiscard]] Contents measure(const Used& used, const Boxes& boxes, const std::atomic<bool>* stop = nullptr);
// The source files of `models`, and the names of those that have none.
struct Sources {
    std::vector<std::filesystem::path> files;
    std::vector<std::string> without;
};
[[nodiscard]] Sources findSources(const std::filesystem::path& projectFolder, const std::vector<std::filesystem::path>& models,
                                  const std::atomic<bool>* stop = nullptr);

// ---- one export at a time

struct State {
    std::uint64_t id = 0; // 0: none yet
    bool running = false;
    bool stopping = false;
    double progress = 0.0;
    std::string phase;
    std::filesystem::path target;
    std::string who; // "" for the person, else the agent's name
    std::optional<Report> report;
    std::string error; // it ended without a copy; empty when it was stopped
};

class Exporter {
public:
    // The program's one: the sheet's and the tool's.
    static Exporter& shared();
    Exporter() = default;
    ~Exporter();
    Exporter(const Exporter&) = delete;
    Exporter& operator=(const Exporter&) = delete;

    // The turn of an export, until run() ends or it is gone.
    class Turn {
    public:
        explicit Turn(Exporter& owner) : owner_(&owner) {}
        ~Turn();
        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;
        // Runs it to its end on the calling thread. `stop` is asked besides Exporter::stop().
        [[nodiscard]] Result<Report> run(const Order& order, const Progress& progress = {}, const std::function<bool()>& stop = {});

    private:
        Exporter* owner_;
        bool ended_ = false;
    };
    // Fails when another export is running.
    [[nodiscard]] Result<std::shared_ptr<Turn>> take(const std::filesystem::path& target, const std::string& who);
    // The whole of it, on a thread of its own, which keeps `scratch` until its end.
    [[nodiscard]] Result<void> start(Order order, std::shared_ptr<Scratch> scratch);
    void stop();
    void stopAndWait(); // for the end of the program
    [[nodiscard]] State state() const;

    // How it is run: a second process of `program`, or for tests something else.
    using Runner = std::function<Result<Report>(const Order&, const Hooks&)>;
    void setRunner(Runner runner);

private:
    mutable std::mutex mutex_;
    State state_;
    std::atomic<bool> stop_{false};
    Runner runner_;
    std::thread thread_;
};

// `program --export-order <file>`: low priority, no window, no GPU, no sound. It ends when this process does.
[[nodiscard]] Exporter::Runner inProcessOf(std::filesystem::path program);

} // namespace avgen::app::exporting
