#include "ui/workspace/notes_model.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace avgen::ui::workspace {

namespace {

double clamp01(double v) { return std::clamp(v, 0.0, 1.0); }

bool exists(const std::function<bool(const std::string&)>& f, const std::string& node) { return !f || f(node); }

} // namespace

NoteDraft draftFromGesture(double x0, double y0, double x1, double y1, double minSpan, std::string source,
                           std::optional<double> time) {
    x0 = clamp01(x0);
    y0 = clamp01(y0);
    x1 = clamp01(x1);
    y1 = clamp01(y1);
    NoteDraft d;
    d.source = std::move(source);
    d.time = time;
    if (std::abs(x1 - x0) < minSpan && std::abs(y1 - y0) < minSpan) {
        d.kind = "pin";
        d.x = x0;
        d.y = y0;
        return d;
    }
    d.kind = "region";
    d.x = std::min(x0, x1);
    d.y = std::min(y0, y1);
    d.x2 = std::max(x0, x1);
    d.y2 = std::max(y0, y1);
    return d;
}

NotePoint snapPoint(const NoteDraft& d) {
    if (d.kind == "region") {
        return {(d.x + d.x2) * 0.5, (d.y + d.y2) * 0.5};
    }
    return {d.x, d.y};
}

NotePoint snapPoint(const Note& n) {
    if (n.kind == "region") {
        return {(n.x + n.x2) * 0.5, (n.y + n.y2) * 0.5};
    }
    return {n.x, n.y};
}

// ---- the model ------------------------------------------------------------------------------------------------------

void NotesModel::reset(std::vector<Note> notes) {
    notes_ = std::move(notes);
    minted_ = 0;
    ++revision_;
}

const Note* NotesModel::find(std::string_view id) const {
    for (const Note& n : notes_) {
        if (n.id == id) {
            return &n;
        }
    }
    return nullptr;
}

Note* NotesModel::mutableFind(std::string_view id) {
    ++revision_; // only a change asks for a note to write to
    for (Note& n : notes_) {
        if (n.id == id) {
            return &n;
        }
    }
    return nullptr;
}

std::vector<const Note*> NotesModel::live() const {
    std::vector<const Note*> out;
    for (const Note& n : notes_) {
        if (n.status != "deleted") {
            out.push_back(&n);
        }
    }
    return out;
}

std::vector<const Note*> NotesModel::open() const {
    std::vector<const Note*> out;
    for (const Note& n : notes_) {
        if (n.status == "open") {
            out.push_back(&n);
        }
    }
    return out;
}

std::size_t NotesModel::openCount() const { return open().size(); }

int NotesModel::numberOf(std::string_view id) const {
    int k = 0;
    for (const Note& n : notes_) {
        if (n.status == "deleted" || n.kind == "drawing") {
            continue;
        }
        ++k;
        if (n.id == id) {
            return k;
        }
    }
    return 0;
}

std::vector<const Note*> NotesModel::openDrawings() const {
    std::vector<const Note*> out;
    for (const Note& n : notes_) {
        if (n.status == "open" && n.kind == "drawing") {
            out.push_back(&n);
        }
    }
    return out;
}

std::optional<nlohmann::json> NotesModel::setMarked(std::string_view id, std::string marked) {
    Note* n = mutableFind(id);
    if (n == nullptr) {
        return std::nullopt;
    }
    n->marked = std::move(marked);
    nlohmann::json r = app::noteRecord(*n);
    n->raw = r;
    return r;
}

std::vector<const Note*> NotesModel::sentWith(std::string_view iteration) const {
    std::vector<const Note*> out;
    for (const Note& n : notes_) {
        if (n.status == "sent" && n.sentIn == iteration) {
            out.push_back(&n);
        }
    }
    return out;
}

std::optional<nlohmann::json> NotesModel::add(const NoteDraft& d, std::string_view idPrefix, std::string iteration,
                                              std::string at, std::string author) {
    if (!app::knownNoteKind(d.kind)) {
        return std::nullopt;
    }
    Note n;
    do {
        n.id = fmt::format("{}/n{}", idPrefix, ++minted_);
    } while (find(n.id) != nullptr);
    n.author = std::move(author);
    n.kind = d.kind;
    n.text = d.text;
    n.source = d.source;
    n.outputJob = d.outputJob;
    n.outputFile = d.outputFile;
    n.outputSha = d.outputSha;
    n.outputCurrent = d.outputCurrent;
    n.outputFrame = d.outputFrame;
    n.outputClipTime = d.outputClipTime;
    n.world = d.world;
    if (d.kind == "drawing") {
        n.shape = d.shape == "arrow" ? "arrow" : "line";
        n.points = d.points;
        for (float& v : n.points) {
            v = static_cast<float>(clamp01(v));
        }
        if (n.points.size() < 2 || n.points.size() % 2 != 0) {
            return std::nullopt;
        }
    }
    n.x = clamp01(d.x);
    n.y = clamp01(d.y);
    n.x2 = clamp01(d.x2);
    n.y2 = clamp01(d.y2);
    n.time = d.time;
    n.timeEnd = d.timeEnd;
    n.node = d.node;
    n.iteration = std::move(iteration);
    n.status = "open";
    n.at = std::move(at);
    nlohmann::json record = app::noteRecord(n);
    n.raw = record;
    notes_.push_back(std::move(n));
    ++revision_;
    return record;
}

std::optional<nlohmann::json> NotesModel::setText(std::string_view id, std::string text) {
    Note* n = mutableFind(id);
    if (n == nullptr) {
        return std::nullopt;
    }
    n->text = std::move(text);
    nlohmann::json r = app::noteRecord(*n);
    n->raw = r;
    return r;
}

std::optional<nlohmann::json> NotesModel::snap(std::string_view id, std::string node) {
    Note* n = mutableFind(id);
    if (n == nullptr) {
        return std::nullopt;
    }
    n->node = std::move(node);
    nlohmann::json r = app::noteRecord(*n);
    n->raw = r;
    return r;
}

std::optional<nlohmann::json> NotesModel::setStatus(std::string_view id, std::string status, std::string sentIn,
                                                     std::string sentMessage) {
    Note* n = mutableFind(id);
    if (n == nullptr || !app::knownNoteStatus(status)) {
        return std::nullopt;
    }
    n->status = std::move(status);
    n->sentIn = std::move(sentIn);
    n->sentMessage = std::move(sentMessage);
    nlohmann::json r = app::noteRecord(*n);
    n->raw = r;
    return r;
}

std::vector<nlohmann::json> NotesModel::projectMoved(const FolderMove& move) {
    std::vector<nlohmann::json> out;
    for (Note& n : notes_) {
        if (move.apply(n.outputFile)) {
            ++revision_;
            n.raw = app::noteRecord(n);
            out.push_back(n.raw);
        }
    }
    return out;
}

std::vector<nlohmann::json> NotesModel::markSent(const std::vector<std::string>& ids, const std::string& iteration,
                                                 const std::string& message) {
    std::vector<nlohmann::json> out;
    for (const std::string& id : ids) {
        if (const Note* n = find(id); n != nullptr && n->status == "open") {
            if (auto r = setStatus(id, "sent", iteration, message)) {
                out.push_back(std::move(*r));
            }
        }
    }
    return out;
}

std::vector<nlohmann::json> NotesModel::resolveSentWith(std::string_view iteration) {
    std::vector<nlohmann::json> out;
    std::vector<std::string> ids;
    for (const Note* n : sentWith(iteration)) {
        ids.push_back(n->id);
    }
    for (const std::string& id : ids) {
        if (auto r = setStatus(id, "resolved", {})) {
            out.push_back(std::move(*r));
        }
    }
    return out;
}

std::vector<nlohmann::json> NotesModel::reopenSentWithMessage(std::string_view message) {
    std::vector<nlohmann::json> out;
    for (std::size_t i = 0; i < notes_.size(); ++i) {
        if (notes_[i].status == "sent" && !message.empty() && notes_[i].sentMessage == message) {
            if (auto r = setStatus(notes_[i].id, "open", {})) {
                out.push_back(std::move(*r));
            }
        }
    }
    return out;
}

std::vector<nlohmann::json> NotesModel::reopenSentWith(std::string_view iteration) {
    std::vector<nlohmann::json> out;
    std::vector<std::string> ids;
    for (const Note* n : sentWith(iteration)) {
        ids.push_back(n->id);
    }
    for (const std::string& id : ids) {
        if (auto r = setStatus(id, "open", {})) {
            out.push_back(std::move(*r));
        }
    }
    return out;
}

// ---- how a note reads -------------------------------------------------------------------------------------------------

NodeLink nodeLink(const Note& n, const std::function<bool(const std::string&)>& exist) {
    if (n.node.empty()) {
        return NodeLink::None;
    }
    return exists(exist, n.node) ? NodeLink::Snapped : NodeLink::Removed;
}

std::string nodeLabel(const Note& n, const std::function<bool(const std::string&)>& exist) {
    switch (nodeLink(n, exist)) {
    case NodeLink::Snapped:
        return n.node;
    case NodeLink::Removed:
        return "node removed";
    case NodeLink::None:
        break;
    }
    return "no node";
}

const char* kindLabel(std::string_view kind) {
    if (kind == "drawing") {
        return "drawing";
    }
    if (kind == "pin") {
        return "pin";
    }
    if (kind == "region") {
        return "region";
    }
    return "time";
}

std::string momentLabel(const Note& n) {
    if (n.outputFrame) {
        return n.outputClipTime ? fmt::format("frame {} ({:.2f} s into the clip)", *n.outputFrame, *n.outputClipTime)
                                : fmt::format("frame {}", *n.outputFrame);
    }
    if (!n.time) {
        return {};
    }
    if (n.timeEnd && *n.timeEnd > *n.time) {
        return fmt::format("{:.1f}-{:.1f} s", *n.time, *n.timeEnd);
    }
    return fmt::format("{:.1f} s", *n.time);
}

std::string whereLabel(const Note& n) {
    if (n.source == "result") {
        const std::string name = std::filesystem::path(n.outputFile).filename().string();
        return name.empty() ? n.outputJob : name;
    }
    return n.world ? "scene" : "viewport";
}

bool visibleAt(const Note& n, double time, double window) {
    if (!n.time) {
        return true;
    }
    const double a = *n.time;
    const double b = n.timeEnd ? std::max(*n.timeEnd, a) : a;
    return time >= a - window && time <= b + window;
}

bool onViewport(const Note& n) { return n.source != "result"; }
bool onResult(const Note& n, std::string_view job) { return n.source == "result" && n.outputJob == job; }

// ---- the pick on a result image ---------------------------------------------------------------------------------------

std::vector<ProbeRect> parseProbeRects(const nlohmann::json& result) {
    std::vector<ProbeRect> out;
    if (!result.is_object()) {
        return out;
    }
    const auto v = result.find("visible");
    if (v == result.end() || !v->is_array()) {
        return out;
    }
    const auto num = [](const nlohmann::json& j, const char* key) {
        const auto it = j.find(key);
        return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
    };
    for (const nlohmann::json& item : *v) {
        if (!item.is_object() || !item.contains("node") || !item["node"].is_string()) {
            continue;
        }
        if (const auto on = item.find("onScreen"); on != item.end() && on->is_boolean() && !on->get<bool>()) {
            continue;
        }
        const auto f = item.find("frame");
        if (f == item.end() || !f->is_object()) {
            continue;
        }
        ProbeRect r;
        r.node = item["node"].get<std::string>();
        r.left = num(*f, "left");
        r.top = num(*f, "top");
        r.right = num(*f, "right");
        r.bottom = num(*f, "bottom");
        out.push_back(std::move(r));
    }
    return out;
}

std::string nodeAtPoint(const std::vector<ProbeRect>& rects, double x, double y) {
    const ProbeRect* best = nullptr;
    double bestArea = 0.0;
    for (const ProbeRect& r : rects) {
        if (x < r.left || x > r.right || y < r.top || y > r.bottom) {
            continue;
        }
        const double area = std::max(0.0, r.right - r.left) * std::max(0.0, r.bottom - r.top);
        if (best == nullptr || area < bestArea) {
            best = &r;
            bestArea = area;
        }
    }
    return best != nullptr ? best->node : std::string{};
}

std::optional<double> momentFromManifest(const nlohmann::json& manifest, std::optional<int> frame) {
    if (!manifest.is_object()) {
        return std::nullopt;
    }
    const auto req = manifest.find("request");
    if (req == manifest.end() || !req->is_object()) {
        return std::nullopt;
    }
    const auto start = req->find("start");
    if (start == req->end() || !start->is_number()) {
        return std::nullopt;
    }
    double t = start->get<double>();
    const auto fps = req->find("fps");
    if (frame && *frame > 0 && fps != req->end() && fps->is_number() && fps->get<double>() > 0.0) {
        t += static_cast<double>(*frame) / fps->get<double>();
    }
    return t;
}

// ---- the revision briefing -----------------------------------------------------------------------------------------------

std::string revisionBriefing(const std::vector<const Note*>& notes, const BriefingFacts& facts) {
    if (notes.empty()) {
        return {};
    }
    std::string out = fmt::format(
        "Review notes from the person ({} open). Address each one and change only what it asks. A note names the node "
        "it was made on, the moment, and the place in the frame (x, y from the top-left, 0..1). A [drawing] is the person's "
        "own pencil mark (red, with a dark outline) drawn over a picture to point at something: those marks belong to the "
        "person, not to the scene. Look at the marked picture to see what they point at, and at the clean original to see "
        "the picture without them.\n",
        notes.size());
    if (!facts.parentSummary.empty()) {
        out += fmt::format("The previous iteration{} said: {}\n", facts.parentNumber > 0 ? fmt::format(" (#{})", facts.parentNumber) : "",
                           facts.parentSummary);
    }
    out += "notes:\n";
    int k = 0;
    for (const Note* n : notes) {
        ++k;
        if (n->kind == "drawing") {
            std::string line = fmt::format("{}. [drawing] {}", k, n->text.empty() ? std::string("no words") : "\"" + n->text + "\"");
            line += fmt::format(" | the person drew {} in red on the picture", n->shape == "arrow" ? "an arrow" : "a line");
            if (const std::string m = momentLabel(*n); !m.empty()) {
                line += " | at " + m;
            }
            if (n->source == "result") {
                line += " | on result " + whereLabel(*n);
                if (!n->outputJob.empty()) {
                    line += " (" + n->outputJob + ")";
                }
            }
            if (const auto f = facts.drawingFiles.find(n->id); f != facts.drawingFiles.end()) {
                line += " | marked picture " + f->second.marked + " | clean original " + f->second.original;
            }
            if (const auto it = facts.iterationNumbers.find(n->iteration); it != facts.iterationNumbers.end()) {
                line += fmt::format(" | made on #{}", it->second);
            }
            out += line + "\n";
            continue;
        }
        std::string line = fmt::format("{}. [{}] \"{}\"", k, kindLabel(n->kind), n->text);
        line += " | node " + (n->node.empty()
                                  ? std::string("none")
                                  : exists(facts.nodeExists, n->node) ? n->node : n->node + " (removed from the scene)");
        if (const std::string m = momentLabel(*n); !m.empty()) {
            line += " | at " + m;
        }
        if (n->world) {
            line += fmt::format(" | at world position ({:.2f}, {:.2f}, {:.2f}) in the scene", (*n->world)[0],
                                (*n->world)[1], (*n->world)[2]);
        } else if (n->kind == "pin") {
            line += fmt::format(" | pin ({:.2f}, {:.2f})", n->x, n->y);
        } else if (n->kind == "region") {
            line += fmt::format(" | region x {:.2f}-{:.2f}, y {:.2f}-{:.2f}", n->x, n->x2, n->y, n->y2);
        }
        if (n->source == "result") {
            line += " | on result " + whereLabel(*n);
            if (!n->outputJob.empty()) {
                line += " (" + n->outputJob + ")";
            }
            if (n->outputCurrent && !*n->outputCurrent) {
                line += ", made from an earlier state of the scene";
            }
        } else if (n->world) {
            line += " | a place in the scene, marked in Inspect (not tied to any camera)";
        } else {
            line += " | on the editor viewport (its camera may differ from the shot's)";
        }
        if (const auto it = facts.iterationNumbers.find(n->iteration); it != facts.iterationNumbers.end()) {
            line += fmt::format(" | made on #{}", it->second);
        }
        if (n->author != "person") {
            line += " | by " + n->author;
        }
        out += line + "\n";
    }
    return out;
}

} // namespace avgen::ui::workspace
