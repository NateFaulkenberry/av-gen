#pragma once

// What everything touched, over the whole piece, without drawing it (ADR-3233). A scan opens a copy of the project
// on an engine of its own and seeks once through it: the steps a seek replays are the ones a render plays, so the log
// it leaves is the one any play, scrub or render of the same project writes. A question about contacts is a question
// to the latest scan.
//
// It runs off the main thread, and uses no graphics device.

#include "contact/contact_log.hpp"
#include "contact/crowd_tally.hpp"
#include "contact/rules.hpp"
#include "contact/statics.hpp"
#include "core/error.hpp"
#include "scene/composition.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace avgen::app {

class Engine;

// What a scan is a function of. A scan whose key is no longer the session's is out of date.
struct ContactScanKey {
    std::uint64_t project = 0;
    std::uint64_t audio = 0;
    std::uint64_t stems = 0;
    double fps = 0.0;
    [[nodiscard]] bool operator==(const ContactScanKey&) const = default;
};
[[nodiscard]] ContactScanKey contactScanKey(const Engine& engine);
// How long the piece is: its sound, or its shots when they go on for longer. 0 when nothing says.
[[nodiscard]] double pieceSeconds(const Engine& engine);

struct ContactScan {
    struct Body {
        std::string name;
        bool character = false; // it has a skeleton
        std::vector<std::string> parts; // its feet
    };
    ContactScanKey key;
    double seconds = 0.0; // from 0 to here
    bool exact = true;    // false: the piece was too heavy to replay from its start
    bool steers = false;  // something in it finds its own way, so a live show's uneven frames can take it elsewhere
    double tookSeconds = 0.0;
    contact::ContactLog log;
    std::vector<contact::DrawnFoot> drawn; // by record; shorter than the log when the last feet were not measured
    std::vector<Body> bodies;
    contact::PlantField plants;
    contact::CrowdTally crowd;
    std::vector<std::string> crowdGroups;   // by person
    std::vector<std::string> crowdSurfaces; // as a crowd's footfalls index them
    contact::Responder responder;           // the scene's rules (ADR-3238)
    std::vector<scene::Composition::CarryReport> carries; // ADR-3254
    // Everything the rules made of the contacts that began in [from, to], oldest first, with what was held back and
    // why. It names things in this scan, which must outlive it.
    [[nodiscard]] std::vector<contact::Answer> answers(double from, double to) const;
};

// The latest scan of the session's project, shared by the job that makes it and everyone who reads it.
class ContactScans {
public:
    void put(std::shared_ptr<const ContactScan> scan);
    [[nodiscard]] std::shared_ptr<const ContactScan> latest() const;

    // The scan being made, so that two questions do not start two.
    struct Running {
        ContactScanKey key;
        double seconds = 0.0;
        std::string job;
    };
    void start(Running running);
    void finish(const std::string& job);
    [[nodiscard]] Running running() const; // no job: none is

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const ContactScan> latest_;
    Running running_;
};

// Asked now and then: how far along, 0..1. Returning false stops the scan.
using ContactScanProgress = std::function<bool(double fraction)>;

// `project` is a copy made for this (Engine::writeProjectCopy). A scan that was stopped returns null.
[[nodiscard]] Result<std::shared_ptr<const ContactScan>> scanContacts(const std::filesystem::path& project,
                                                                      const ContactScanKey& key, double seconds,
                                                                      const ContactScanProgress& progress = {});

} // namespace avgen::app
