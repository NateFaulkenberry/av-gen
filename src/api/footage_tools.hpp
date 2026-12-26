#pragma once

// footage.look, footage.split and footage.read (ADR-3296): a person's own filmed takes, from one raw video to motion files a
// character can use. The work is footage/ (decoding, the person, the split, the reader); this is the tools' side of it:
// paths, limits, jobs and what the answers say.

#include "footage/footage.hpp"

#include <string>

namespace avgen::api {

// "2:07.5", the way every footage tool and sheet writes a time.
[[nodiscard]] std::string footageTime(double seconds);
// "2:07.5 long, 1080 x 1920, 59.94 pictures a second", what the agent and the person are told about a video.
[[nodiscard]] std::string footageText(const footage::Info& info);
// "about 12 minutes".
[[nodiscard]] std::string footageDuration(double seconds);

} // namespace avgen::api
