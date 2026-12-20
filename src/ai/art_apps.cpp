#include "ai/art_apps.hpp"

#include <algorithm>

namespace avgen::ai {

nlohmann::json AppStatus::toJson() const {
    return nlohmann::json{{"app", app},
                          {"title", title},
                          {"available", available},
                          {"reason", reason},
                          {"installed", installed},
                          {"version", version},
                          {"window", window == AppWindow::StudioOwned ? "studioOwned" : "none"},
                          {"needsGpu", needsGpu},
                          {"licencePorts", licencePorts},
                          {"capabilities", capabilities}};
}

std::string artAppTitle(std::string_view app) {
    if (app == "blender") {
        return "Blender";
    }
    if (app == "houdini") {
        return "Houdini";
    }
    if (app == "designer") {
        return "Substance 3D Designer";
    }
    if (app == "painter") {
        return "Substance 3D Painter";
    }
    if (app == "sampler") {
        return "Substance 3D Sampler";
    }
    return std::string(app);
}

const AppStatus* ArtApps::find(std::string_view app) const {
    const auto it = std::find_if(apps.begin(), apps.end(), [&](const AppStatus& s) { return s.app == app; });
    return it == apps.end() ? nullptr : &*it;
}

bool ArtApps::available(std::string_view app) const {
    const AppStatus* s = find(app);
    return s != nullptr && s->available;
}

bool ArtApps::any() const {
    return std::any_of(apps.begin(), apps.end(), [](const AppStatus& s) { return s.available; });
}

ArtApps ArtApps::blenderOnly(bool available) {
    AppStatus b;
    b.app = "blender";
    b.title = "Blender";
    b.available = available;
    b.installed = available;
    if (!available) {
        b.reason = "Blender is off";
    }
    return ArtApps{{b}};
}

} // namespace avgen::ai
