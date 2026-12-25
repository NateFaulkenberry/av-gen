#pragma once

// Installing the reader of filmed takes from Settings (ADR-3296): the script the command line uses (tools/film_motion/install.sh,
// ADR-3288), run off the UI's thread, with progress and a stop. It is started by a person who read the licences and agreed in
// that window, and by nothing else: no tool, no agent and no request over the API reaches this.

#include <filesystem>
#include <memory>
#include <string>

namespace avgen::footage {

inline constexpr double kInstallGigabytes = 9.0;

struct InstallState {
    enum class Stage { Idle, Running, Done, Failed, Stopped };
    Stage stage = Stage::Idle;
    double progress = 0.0; // 0..1, by what has arrived
    std::string doing;     // "downloading vitpose.pth"
    std::string message;   // why it failed
    std::filesystem::path folder;
};

class ReaderInstaller {
public:
    ReaderInstaller();
    ~ReaderInstaller(); // stops one that runs, and waits for it
    ReaderInstaller(const ReaderInstaller&) = delete;
    ReaderInstaller& operator=(const ReaderInstaller&) = delete;

    // `agreed` is the person's own yes in this window; without it nothing starts. What is already in the folder and whole is kept.
    void install(const std::filesystem::path& folder, bool agreed);
    // Checks an installation that is there, every file against the published one.
    void check(const std::filesystem::path& folder, bool agreed);
    void stop();
    [[nodiscard]] InstallState state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace avgen::footage
