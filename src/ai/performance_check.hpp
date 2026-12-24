#pragma once

// What a finished performance is measured for (ADR-3282): faults a person would see and no taste would forgive. Read off the file
// the engine plays, with the engine's own loader, so it judges what will be on the screen and not what Blender meant.
//
// It reads joints and skin and nothing else. A take with no findings is not a good performance, only one with nothing broken.

#include "core/error.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ai {

// What the run that made the take wrote beside it, read as untrusted text (`readMadeFile`).
struct MadeTake {
    struct PathPoint {
        double time = 0.0;
        glm::vec2 at{0.0f}; // the model's own axes: x, z
        float turn = 0.0f;  // degrees about +Y
    };
    struct Stand {
        std::string joint;
        double from = 0.0;
        double to = 0.0;
    };
    struct Reach {
        std::string joint;
        std::string side;
        double at = 0.0;
        int frame = 0;
        glm::vec3 point{0.0f};
    };
    std::string clip;
    double fps = 30.0;
    int frames = 0;
    double seconds = 0.0;
    float facing = 0.0f; // the model's own, degrees about +Y from +Z
    float unit = 1.0f;   // metres of this body to one of a body with 0.9 m legs
    std::vector<PathPoint> path; // empty: it stays where it is
    std::vector<Stand> stands;
    std::vector<Reach> reaches;
    std::map<std::string, std::vector<std::string>> feet; // "L" and "R": the ankle, and the ball where there is one
    std::map<std::string, std::vector<glm::vec3>> joints; // by name, a place a frame
    std::vector<std::pair<std::string, std::string>> limbs;
};
[[nodiscard]] Result<MadeTake> readMadeTake(const nlohmann::json& doc);

struct PerformanceFinding {
    std::string code;   // foot_slide, foot_moves, turn, stretch, floor, reach, loop, length, engine
    std::string what;   // for a person, with the numbers
    double at = 0.0;    // the second of the worst of it
    std::string joint;
    [[nodiscard]] nlohmann::json toJson() const;
};

struct PerformanceReport {
    std::vector<PerformanceFinding> findings;
    std::vector<std::string> notes; // worth a look, and perhaps meant
    nlohmann::json measured = nlohmann::json::object();
    [[nodiscard]] nlohmann::json toJson() const;
};

// `strikes`: seconds at which the performance means a sudden move. `loop`: it is meant to repeat.
[[nodiscard]] Result<PerformanceReport> checkTake(const std::filesystem::path& glb, const MadeTake& made, std::span<const double> strikes,
                                                  bool loop);

// The largest distance, in millimetres, between a joint of `clip` in `a` and the same joint of it in `b`, over every frame.
// Joints are matched by name; one only one file has is an error.
[[nodiscard]] Result<double> compareClips(const std::filesystem::path& a, const std::filesystem::path& b, const std::string& clip, double fps);

// The clips of a file and their lengths, as the engine reads them.
[[nodiscard]] Result<std::map<std::string, double>> clipLengths(const std::filesystem::path& glb);

} // namespace avgen::ai
