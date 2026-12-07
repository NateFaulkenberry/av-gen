#include "ui/workspace/create_results_logic.hpp"

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <filesystem>
#include <optional>

namespace avgen::ui::workspace {

namespace {

std::string str(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

bool endsWith(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        const char a = s[s.size() - suffix.size() + i];
        const char b = suffix[i];
        if ((a >= 'A' && a <= 'Z' ? a - 'A' + 'a' : a) != b) {
            return false;
        }
    }
    return true;
}

} // namespace

std::vector<ResultCard> parseOutputs(const nlohmann::json& result) {
    std::vector<ResultCard> out;
    if (!result.is_object()) {
        return out;
    }
    const auto outputs = result.find("outputs");
    if (outputs == result.end() || !outputs->is_array()) {
        return out;
    }
    for (const nlohmann::json& o : *outputs) {
        if (!o.is_object()) {
            continue;
        }
        ResultCard c;
        c.job = str(o, "job");
        const auto files = o.find("files");
        if (c.job.empty() || files == o.end() || !files->is_array() || files->empty()) {
            continue;
        }
        c.kind = str(o, "kind") == "sequence" ? ResultKind::Clip : ResultKind::Still;
        c.at = str(o, "created");
        if (c.at.empty()) {
            c.at = str(o, "finished");
        }
        c.manifest = str(o, "manifest");
        if (const auto prov = o.find("provenance"); prov != o.end() && prov->is_object()) {
            if (const auto r = prov->find("render"); r != prov->end() && r->is_object()) {
                c.tier = str(*r, "tier");
                c.history = str(*r, "history");
            }
        }
        if (const auto cur = o.find("current"); cur != o.end() && cur->is_boolean()) {
            c.current = cur->get<bool>();
        }
        // The first PNG by frame (a capture has one); a video is shown by its kind.
        const nlohmann::json* first = nullptr;
        std::int64_t firstFrame = 0;
        bool anyPresent = false;
        for (const nlohmann::json& f : *files) {
            if (!f.is_object()) {
                continue;
            }
            const std::string path = str(f, "path");
            if (const auto p = f.find("present"); p == f.end() || !p->is_boolean() || p->get<bool>()) {
                anyPresent = true;
            }
            if (endsWith(path, ".png")) {
                const std::int64_t frame = f.value("frame", std::int64_t{0});
                if (first == nullptr || frame < firstFrame) {
                    first = &f;
                    firstFrame = frame;
                }
            } else if (c.video.empty() && (endsWith(path, ".mp4") || endsWith(path, ".mov"))) {
                c.video = path;
            }
            ++c.frames;
        }
        c.present = anyPresent;
        if (first != nullptr) {
            c.image = str(*first, "path");
            c.imageHash = str(*first, "sha256");
        }
        const std::string named = !c.image.empty() ? c.image : !c.video.empty() ? c.video : str(files->front(), "path");
        const std::filesystem::path p(named);
        c.title = c.kind == ResultKind::Clip && c.video.empty() ? p.parent_path().filename().string()
                                                                 : p.stem().string();
        if (c.title.empty()) {
            c.title = c.job;
        }
        out.push_back(std::move(c));
    }
    return out;
}

std::vector<IterationWindow> iterationWindows(const IterationLog& log) {
    std::vector<IterationWindow> out;
    for (const Iteration& it : log.iterations()) {
        const auto from = parseIsoTime(it.at);
        if (!from) {
            continue;
        }
        IterationWindow w;
        w.id = it.id;
        w.n = it.n;
        w.from = *from;
        if (it.outcome) {
            w.to = parseIsoTime(it.outcome->at);
        }
        out.push_back(std::move(w));
    }
    // A window with no outcome (running, or the run that made it ended first) ends where the next iteration starts.
    for (std::size_t i = 0; i + 1 < out.size(); ++i) {
        if (!out[i].to) {
            out[i].to = out[i + 1].from;
        }
    }
    return out;
}

const char* filterLabel(ResultFilter f) {
    switch (f) {
    case ResultFilter::Everything: return "Everything";
    case ResultFilter::Stills: return "Stills";
    case ResultFilter::Clips: return "Clips";
    case ResultFilter::ThisIteration: return "This iteration";
    }
    return "Everything";
}

std::optional<ResultFilter> filterFromName(std::string_view name) {
    if (name == "everything") return ResultFilter::Everything;
    if (name == "stills") return ResultFilter::Stills;
    if (name == "clips") return ResultFilter::Clips;
    if (name == "iteration") return ResultFilter::ThisIteration;
    return std::nullopt;
}

std::vector<ResultGroup> groupResults(std::vector<ResultCard> cards, const std::vector<IterationWindow>& windows,
                                      ResultFilter filter, const std::map<std::string, std::string>& sources,
                                      const std::map<std::string, ResultAttachment>& attached) {
    // Newest iteration first, then Other results.
    std::vector<ResultGroup> groups;
    for (auto w = windows.rbegin(); w != windows.rend(); ++w) {
        groups.push_back(ResultGroup{fmt::format("Iteration {}", w->n), w->id, w->n, {}});
    }
    ResultGroup other{"Other results", {}, 0, {}};
    for (ResultCard& c : cards) {
        if ((filter == ResultFilter::Stills && c.kind != ResultKind::Still) ||
            (filter == ResultFilter::Clips && c.kind != ResultKind::Clip)) {
            continue;
        }
        c.older = !c.current;
        const auto made = parseIsoTime(c.at);
        const IterationWindow* owner = nullptr;
        if (const auto a = attached.find(c.job); a != attached.end()) {
            for (const IterationWindow& w : windows) {
                if (w.id == a->second.iteration) {
                    owner = &w;
                    c.moment = a->second.moment;
                    c.momentTime = a->second.time;
                    c.title = a->second.moment;
                }
            }
        }
        if (owner == nullptr && made) {
            for (const IterationWindow& w : windows) {
                if (owner == nullptr && *made >= w.from && (!w.to || *made <= *w.to)) {
                    // The earliest window that holds it: journal times are whole seconds, so an iteration's end and
                    // the next one's start can share a second, and a render is made during a run, not at its start.
                    owner = &w;
                }
            }
        }
        if (const auto s = sources.find(c.job); s != sources.end()) {
            c.author = s->second == "Assistant" ? std::string("Orchestrator") : s->second;
        }
        if (owner != nullptr) {
            c.iteration = owner->id;
            c.n = owner->n;
            if (c.author.empty()) {
                c.author = "Orchestrator";
            }
            for (ResultGroup& g : groups) {
                if (g.iteration == owner->id) {
                    g.cards.push_back(std::move(c));
                    break;
                }
            }
        } else {
            other.cards.push_back(std::move(c));
        }
    }
    if (filter == ResultFilter::ThisIteration) {
        std::vector<ResultGroup> only;
        if (!groups.empty() && !groups.front().cards.empty()) {
            only.push_back(std::move(groups.front()));
        }
        return only;
    }
    groups.push_back(std::move(other));
    std::erase_if(groups, [](const ResultGroup& g) { return g.cards.empty(); });
    const auto newestFirst = [](const ResultCard& a, const ResultCard& b) {
        if (a.review() != b.review()) {
            return b.review(); // the iteration's own renders, then its review moments
        }
        if (a.review() && a.momentTime != b.momentTime) {
            return a.momentTime < b.momentTime;
        }
        const auto ta = parseIsoTime(a.at);
        const auto tb = parseIsoTime(b.at);
        if (ta && tb && *ta != *tb) {
            return *ta > *tb;
        }
        return a.job > b.job;
    };
    for (ResultGroup& g : groups) {
        std::stable_sort(g.cards.begin(), g.cards.end(), newestFirst);
    }
    return groups;
}

} // namespace avgen::ui::workspace
