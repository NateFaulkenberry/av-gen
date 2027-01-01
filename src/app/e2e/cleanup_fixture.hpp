#pragma once

// A made-up project with the past an automatic clean-up works on (ADR-3385), for the tests in tests_cleanup.cpp: the Audio
// Response Lab example, three rounds in its history, the pictures and clips an agent rendered in the first, and one picture
// of the person's own. Everything is written by the test; nothing is read but the example.

#include "assets/image.hpp"
#include "assets/video_writer.hpp"
#include "core/hash.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace avgen::app::e2e::cleanup_fixture {

namespace fs = std::filesystem;
using nlohmann::json;

inline constexpr int kPictures = 24;                      // renders/checks/a<i>.png
inline constexpr const char* kClip = "renders/clips/walk.mp4"; // three seconds, with a note on each of kMarks
inline constexpr double kClipFps = 10.0;
inline constexpr std::array<int, 2> kMarks{3, 24};        // frames
inline constexpr const char* kMine = "renders/mine.png";
inline int grey(int frame) { return 20 + 7 * frame; } // what the clip's frame shows

inline std::string at(int round) { return fmt::format("2026-01-0{}T08:00:00Z", round); }
inline void journal(const fs::path& project, const std::string& line) {
    fs::create_directories(project / ".avgen/studio");
    std::ofstream(project / ".avgen/studio/journal.jsonl", std::ios::app) << line << "\n";
}
inline void date(const fs::path& file) { // on the first round's day: a file touched since is the current round's
    fs::last_write_time(file, std::chrono::file_clock::from_sys(std::chrono::sys_days(std::chrono::year(2026) / 1 / 1) + std::chrono::hours(9)));
}
inline std::string jobOf(const std::string& path) { return "s-e2e/job-" + fs::path(path).stem().string(); }

// The record Studio's renderer leaves beside a file an agent rendered.
inline void record(const fs::path& project, const std::string& path, std::size_t frames) {
    std::ifstream in(project / path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    const bool clip = frames > 0;
    json r{{"format", "avgen-render"}, {"version", 1}, {"id", jobOf(path)}, {"kind", clip ? "sequence" : "capture"}, {"created", at(1)}, {"finished", at(1)},
           {"outputs", {{{"path", fs::path(path).filename().string()}, {"bytes", bytes.size()}, {"sha256", sha256Hex(bytes)}}}},
           {"request", {{"start", 0.0}, {"end", clip ? static_cast<double>(frames) / kClipFps : 0.04}, {"fps", kClipFps}, {"width", 160}, {"height", 96}, {"view", "full"}}},
           {"provenance", {{"actor", {{"role", "art"}}}, {"session", {{"client", {{"kind", "studio-agent"}}}}}, {"render", {{"tier", "offline"}}}}}};
    if (clip) {
        r["frameHashes"] = std::vector<std::string>(frames, "0");
    }
    std::ofstream(project / (path + ".avgen-render.json")) << r.dump();
    date(project / path);
    date(project / (path + ".avgen-render.json"));
}

inline std::string clip(const fs::path& project, const std::string& path, int frames) {
    constexpr std::uint32_t w = 160, h = 96;
    assets::VideoSettings s;
    s.width = w;
    s.height = h;
    s.fps = kClipFps;
    auto writer = assets::openVideoWriter(project / path, s);
    if (!writer) {
        return writer.error().message;
    }
    for (int i = 0; i < frames; ++i) {
        std::vector<std::uint8_t> rgba(std::size_t{w} * h * 4, static_cast<std::uint8_t>(grey(i % 32)));
        if (const auto r = (*writer)->writeFrame(rgba); !r) {
            return r.error().message;
        }
    }
    if (const auto r = (*writer)->finish(); !r) {
        return r.error().message;
    }
    record(project, path, static_cast<std::size_t>(frames));
    return {};
}

// Makes the project in `folder` (removed first) from the example in `repo`. Its file, or empty with `why` set.
inline fs::path make(const fs::path& repo, const fs::path& folder, std::string& why, bool clips = true) {
    std::error_code ec;
    fs::remove_all(folder, ec);
    for (const char* sub : {"renders/checks", "renders/clips"}) {
        fs::create_directories(folder / sub);
    }
    for (const char* file : {"audio-response-lab.json", "audio-response-lab.scene.json"}) {
        fs::copy_file(repo / "tests/fixtures/response-board" / file, folder / file, ec);
        if (ec) {
            why = std::string("could not copy ") + file + ": " + ec.message();
            return {};
        }
        date(folder / file);
    }
    for (int n = 1; n <= 3; ++n) {
        const std::string id = fmt::format("s-e2e/task-{}", n);
        journal(folder, json{{"v", 1}, {"type", "iteration"}, {"id", id}, {"n", n}, {"request", "Look at the scene"}, {"at", at(n)}}.dump());
        journal(folder, json{{"v", 1}, {"type", "outcome"}, {"iteration", id}, {"state", "completed"}, {"summary", "Done."}, {"error", ""},
                             {"byAgent", {{"art", {{"toolCalls", 3}}}}}, {"at", at(n)}}.dump());
    }
    // Nothing is rendered for review after a round: it would only take time.
    journal(folder, R"({"v":1,"type":"reviewset","enabled":false,"moments":[],"at":"2026-01-01T08:00:00Z"})");
    for (int i = 0; i < kPictures; ++i) {
        const std::string path = fmt::format("renders/checks/a{}.png", i);
        if (!assets::writePng(folder / path, 32, 32, std::vector<std::uint8_t>(32 * 32 * 4, static_cast<std::uint8_t>(40 + i)))) {
            why = "could not write a picture";
            return {};
        }
        record(folder, path, 0);
    }
    if (!assets::writePng(folder / kMine, 32, 32, std::vector<std::uint8_t>(32 * 32 * 4, 200))) {
        why = "could not write a picture";
        return {};
    }
    date(folder / kMine);
    // The marked clip is the shortest: of an old round's clips the two longest stay whole.
    for (const auto& [path, frames] : {std::pair{std::string(kClip), 30}, std::pair{std::string("renders/clips/long.mp4"), 60},
                                       std::pair{std::string("renders/clips/longest.mp4"), 70}}) {
        if (!clips) {
            break;
        }
        if (why = clip(folder, path, frames); !why.empty()) {
            return {};
        }
    }
    for (const int f : kMarks) {
        journal(folder, json{{"v", 1}, {"type", "note"}, {"id", fmt::format("s-e2e/n{}", f)}, {"author", "person"}, {"kind", "pin"}, {"text", fmt::format("frame {}", f)},
                             {"status", "sent"}, {"iteration", "s-e2e/task-1"}, {"sentIn", "s-e2e/task-2"}, {"at", at(1)},
                             {"anchor", {{"source", "result"}, {"x", f == kMarks[0] ? 0.25 : 0.75}, {"y", 0.5},
                                         {"output", {{"job", jobOf(kClip)}, {"file", (folder / kClip).string()}, {"frame", f}, {"clipTime", f / kClipFps}, {"sha256", ""}, {"current", true}}}}}}
                            .dump());
    }
    return folder / "audio-response-lab.json";
}

inline int picturesLeft(const fs::path& project) {
    int n = 0;
    for (int i = 0; i < kPictures; ++i) {
        n += fs::exists(project / fmt::format("renders/checks/a{}.png", i)) ? 1 : 0;
    }
    return n;
}

} // namespace avgen::app::e2e::cleanup_fixture
