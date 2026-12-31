#include "ui/workspace/create_results_logic.hpp"

#include "assets/small_copies.hpp"

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"
#include "ui/workspace/notes_model.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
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

std::string actorAuthor(std::string_view role) {
    if (role.empty() || role == "person") {
        return {};
    }
    if (isOrchestratorRole(role)) {
        return "Orchestrator";
    }
    if (role.find(':') != std::string_view::npos) {
        return {}; // an outside client ("mcp:name"): the job feed's source names it
    }
    return agentAuthor(role);
}

namespace {
// The picture kept in place of a result whose own file the clean-up removed: shown as a still, whatever it was.
void showSmallCopy(ResultCard& c, std::string file) {
    if (!c.small) {
        for (const std::string* was : {&c.image, &c.video}) {
            if (!was->empty() && (c.originals.empty() || c.originals.front() != *was)) {
                c.originals.push_back(*was);
            }
        }
    }
    c.keptAt = assets::markedCopyTime(file);
    c.kind = ResultKind::Still;
    c.image = std::move(file);
    c.imageHash.clear();
    c.video.clear();
    c.sequence = false;
    c.present = true;
    c.small = true;
    if (c.isFinal) {
        c.isFinal = false;
        c.previewReasons = {"small copy"}; // whatever the original was
    }
}

std::string momentTitle(const std::string& clip, std::int64_t ms) { return fmt::format("{}, {:.2f} s", clip, static_cast<double>(ms) / 1000.0); }

// A card for each marked moment of a removed clip after the first, which `c` shows.
void addKeptMoments(std::vector<ResultCard>& out, ResultCard c, const std::vector<std::string>& files) {
    if (!c.keptAt) {
        out.push_back(std::move(c));
        return;
    }
    const std::string job = c.job, title = c.title;
    for (const std::string& file : files) {
        const std::optional<std::int64_t> at = assets::markedCopyTime(file);
        if (!at) {
            continue;
        }
        ResultCard one = c;
        showSmallCopy(one, file);
        one.title = momentTitle(title, *at);
        if (at != c.keptAt) {
            one.originals.clear(); // the clip's names lead to the first card
            one.clipJob = job;
            one.job = fmt::format("{}@{}", job, *at);
        }
        out.push_back(std::move(one));
    }
}
} // namespace

std::string finalLabel(const ResultCard& c, bool brief) {
    if (!c.isFinal || *c.isFinal) {
        return c.isFinal ? "Final" : "";
    }
    if (brief && c.previewReasons.size() > 1) {
        return fmt::format("Preview: {} +{}", c.previewReasons.front(), c.previewReasons.size() - 1);
    }
    return c.previewReasons.empty() ? std::string("Preview") : fmt::format("Preview: {}", fmt::join(c.previewReasons, ", "));
}

bool noteOnCard(const Note& n, const ResultCard& c) {
    if (onResult(n, c.job) && (!c.keptAt || !n.outputClipTime)) {
        return true; // made on this very picture
    }
    return c.keptAt && n.outputClipTime && onResult(n, c.clipJob.empty() ? c.job : c.clipJob) &&
           std::llround(*n.outputClipTime * 1000.0) == *c.keptAt;
}

std::string cardForNote(const Note& n, const std::vector<ResultGroup>& groups) {
    for (const ResultGroup& g : groups) {
        for (const ResultCard& c : g.cards) {
            if (c.keptAt && noteOnCard(n, c)) {
                return c.job;
            }
        }
    }
    return n.outputJob;
}

std::vector<ResultCard> agentPreviewCards(const IterationLog& log, const std::filesystem::path& projectFolder,
                                          const std::function<bool(const std::filesystem::path&)>& exists) {
    std::vector<ResultCard> out;
    for (const Iteration& it : log.iterations()) {
        for (const DelegationView& d : delegationViews(it, log.messages())) {
            for (const app::JournalProduced& p : d.produced) {
                const std::filesystem::path rel(p.path);
                const bool film = rel.extension() == ".mp4";
                if ((!film && rel.extension() != ".png") || rel.parent_path().filename() != "preview") {
                    continue;
                }
                ResultCard c;
                const std::filesystem::path abs = rel.is_absolute() ? rel : projectFolder / rel;
                c.job = "agent:" + d.id + ":" + p.path;
                c.title = rel.stem().string();
                c.author = agentAuthor(d.agent);
                c.actor = d.agent;
                c.art = true;
                c.at = it.at;
                c.kind = film ? ResultKind::Clip : ResultKind::Still;
                (film ? c.video : c.image) = abs.string();
                c.imageHash = film ? std::string() : p.sha256;
                c.present = exists ? exists(abs) : true;
                std::vector<std::string> kept;
                if (!c.present) {
                    // ADR-3385: an older preview may be kept small. One that is gone altogether has no card, as a render
                    // that is gone has none.
                    kept = assets::smallCopiesOf(projectFolder, abs);
                    if (kept.empty()) {
                        continue;
                    }
                    showSmallCopy(c, kept.front());
                }
                c.current = true;
                c.iteration = it.id;
                c.n = it.n;
                addKeptMoments(out, std::move(c), kept);
            }
        }
    }
    return out;
}

namespace {

std::string hostOf(std::string url) {
    if (const std::size_t scheme = url.find("://"); scheme != std::string::npos) {
        url = url.substr(scheme + 3);
    }
    url = url.substr(0, url.find_first_of("/?#"));
    if (const std::size_t at = url.rfind('@'); at != std::string::npos) {
        url = url.substr(at + 1);
    }
    if (const std::size_t colon = url.rfind(':'); colon != std::string::npos && url.find(']') == std::string::npos) {
        url = url.substr(0, colon);
    }
    return url;
}

bool isPictureExtension(const std::filesystem::path& p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return e == ".png" || e == ".jpg" || e == ".jpeg";
}

} // namespace

std::vector<ResultCard> referenceCards(const std::filesystem::path& projectFolder,
                                       const std::vector<IterationWindow>& windows) {
    std::vector<ResultCard> out;
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const char* sub : {"web", "boards"}) {
        const fs::path dir = projectFolder / "references" / sub;
        if (!fs::is_directory(dir, ec)) {
            continue;
        }
        for (const fs::directory_entry& e : fs::directory_iterator(dir, ec)) {
            if (!e.is_regular_file(ec) || !isPictureExtension(e.path())) {
                continue;
            }
            ResultCard c;
            c.reference = true;
            c.kind = ResultKind::Still;
            c.title = e.path().stem().string();
            c.image = e.path().string();
            c.present = true;
            c.current = true;
            c.job = "ref:" + e.path().lexically_relative(projectFolder).generic_string();
            fs::path note = e.path();
            note.replace_extension(".source.json");
            nlohmann::json j;
            if (std::ifstream in(note); in) {
                j = nlohmann::json::parse(in, nullptr, false);
            }
            if (j.is_object()) {
                c.at = str(j, "fetchedAt");
                c.imageHash = str(j, "sha256");
                if (j.value("board", false)) {
                    const auto m = j.find("members");
                    const std::size_t n = m != j.end() && m->is_array() ? m->size() : 0;
                    c.source = n > 0 ? fmt::format("Board of {}", n) : std::string("Board");
                } else {
                    c.sourceUrl = str(j, "finalUrl").empty() ? str(j, "url") : str(j, "finalUrl");
                    c.source = hostOf(c.sourceUrl);
                }
            }
            if (c.at.empty()) {
                // No note: the file's own time, in the journal's format.
                const auto t = fs::last_write_time(e.path(), ec);
                if (!ec) {
                    const auto sys = std::chrono::system_clock::now() +
                                     std::chrono::duration_cast<std::chrono::system_clock::duration>(t - fs::file_time_type::clock::now());
                    const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
                    std::tm tm{};
                    gmtime_r(&tt, &tm);
                    char buf[32];
                    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
                    c.at = buf;
                }
            }
            if (const auto made = parseIsoTime(c.at)) {
                for (const IterationWindow& w : windows) {
                    if (*made >= w.from && (!w.to || *made <= *w.to)) {
                        c.iteration = w.id;
                        c.n = w.n;
                        break;
                    }
                }
            }
            out.push_back(std::move(c));
        }
    }
    // A fetched texture set (references/textures/<name>/ with <name>.source.json beside it) is one card: its colour map,
    // when the note names one a card can show.
    const fs::path textures = projectFolder / "references" / "textures";
    for (const fs::directory_entry& e : fs::is_directory(textures, ec) ? fs::directory_iterator(textures, ec) : fs::directory_iterator()) {
        if (!e.is_regular_file(ec) || e.path().extension() != ".json" || e.path().stem().extension() != ".source") {
            continue;
        }
        nlohmann::json j;
        if (std::ifstream in(e.path()); in) {
            j = nlohmann::json::parse(in, nullptr, false);
        }
        if (!j.is_object() || !j.value("textureSet", false) || !j.contains("cardImage") || !j.at("cardImage").is_string()) {
            continue;
        }
        const fs::path image = projectFolder / j.at("cardImage").get<std::string>();
        if (!fs::is_regular_file(image, ec) || !isPictureExtension(image)) {
            continue;
        }
        ResultCard c;
        c.reference = true;
        c.kind = ResultKind::Still;
        c.title = e.path().stem().stem().string();
        c.image = image.string();
        c.present = true;
        c.current = true;
        c.job = "ref:" + image.lexically_relative(projectFolder).generic_string();
        c.at = str(j, "fetchedAt");
        if (j.contains("finalUrls") && j.at("finalUrls").is_array() && !j.at("finalUrls").empty() && j.at("finalUrls")[0].is_string()) {
            c.sourceUrl = j.at("finalUrls")[0].get<std::string>();
        } else if (j.contains("urls") && j.at("urls").is_array() && !j.at("urls").empty() && j.at("urls")[0].is_string()) {
            c.sourceUrl = j.at("urls")[0].get<std::string>();
        }
        c.source = hostOf(c.sourceUrl);
        if (const auto made = parseIsoTime(c.at)) {
            for (const IterationWindow& w : windows) {
                if (*made >= w.from && (!w.to || *made <= *w.to)) {
                    c.iteration = w.id;
                    c.n = w.n;
                    break;
                }
            }
        }
        out.push_back(std::move(c));
    }
    std::sort(out.begin(), out.end(), [](const ResultCard& a, const ResultCard& b) { return a.job < b.job; });
    return out;
}

bool ResultsPoll::due(const Facts& f, std::chrono::steady_clock::time_point now) {
    wanted_ = wanted_ || !f.known || f.generation != asked_.generation || f.iterations != asked_.iterations ||
              f.outcomes != asked_.outcomes || f.unfinishedJobs < asked_.unfinishedJobs || f.cleanups != asked_.cleanups;
    asked_ = f;
    if (f.show || (!wanted_ && !(f.visible && now - at_ > kEvery))) {
        return false;
    }
    wanted_ = false;
    at_ = now;
    return true;
}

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
            // ADR-2405/2420: who submitted the job, fixed by the engine when it was submitted.
            if (const auto a = prov->find("actor"); a != prov->end() && a->is_object()) {
                c.actor = str(*a, "role");
                c.author = actorAuthor(c.actor);
            }
        }
        if (const auto fin = o.find("final"); fin != o.end() && fin->is_boolean()) {
            c.isFinal = fin->get<bool>();
            if (const auto why = o.find("previewReasons"); why != o.end() && why->is_array()) {
                for (const nlohmann::json& w : *why) {
                    if (w.is_string()) {
                        c.previewReasons.push_back(w.get<std::string>());
                    }
                }
            }
        }
        if (const auto cur = o.find("current"); cur != o.end() && cur->is_boolean()) {
            c.current = cur->get<bool>();
        } else if (cur != o.end() && cur->is_null()) {
            c.currentKnown = false;
        }
        // The first PNG by frame (a capture has one); a video is shown by its kind.
        const nlohmann::json* first = nullptr;
        std::int64_t firstFrame = 0;
        bool anyPresent = false;
        int pngFiles = 0;
        for (const nlohmann::json& f : *files) {
            if (!f.is_object()) {
                continue;
            }
            const std::string path = str(f, "path");
            if (const auto p = f.find("present"); p == f.end() || !p->is_boolean() || p->get<bool>()) {
                anyPresent = true;
            }
            if (endsWith(path, ".png")) {
                ++pngFiles;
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
        std::vector<std::string> kept;
        for (std::size_t i = 0; !anyPresent && kept.empty() && i < files->size(); ++i) {
            const nlohmann::json& f = (*files)[i];
            if (const auto s = f.is_object() ? f.find("smallCopies") : f.end(); f.is_object() && s != f.end() && s->is_array()) {
                for (const nlohmann::json& one : *s) {
                    if (one.is_string()) {
                        kept.push_back(one.get<std::string>());
                    }
                }
            }
        }
        // A render of one picture (a one-frame range written as PNG) is a still, not a clip of one frame: nothing to play.
        // Two or more PNGs stay a sequence, and a video stays a clip. It keeps its folder's name: every one would be
        // called frame_000000 otherwise.
        const bool onePicture = c.kind == ResultKind::Clip && c.video.empty() && pngFiles == 1;
        if (onePicture) {
            c.kind = ResultKind::Still;
        }
        // A rendered image sequence plays in the viewer like a video: it is named by its first frame.
        c.sequence = c.kind == ResultKind::Clip && c.video.empty() && !c.image.empty();
        if (c.sequence) {
            c.video = c.image;
        }
        const std::string named = !c.image.empty() ? c.image : !c.video.empty() ? c.video : str(files->front(), "path");
        const std::filesystem::path p(named);
        c.title = (c.kind == ResultKind::Clip && (c.video.empty() || c.sequence)) || onePicture
                      ? p.parent_path().filename().string()
                      : p.stem().string();
        if (c.title.empty()) {
            c.title = c.job;
        }
        if (!kept.empty()) { // after the title: it is the result's own, not the small copy's
            showSmallCopy(c, kept.front());
        }
        addKeptMoments(out, std::move(c), kept);
    }
    return out;
}

std::vector<IterationWindow> iterationWindows(const IterationLog& log) {
    std::vector<IterationWindow> out;
    for (const Iteration& it : log.iterations()) {
        if (isConversation(it)) {
            continue; // ADR-2651: a conversation turn has no results group
        }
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
                                      const std::map<std::string, ResultAttachment>& attached,
                                      const std::vector<ResultCard>& agentCards) {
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
        c.madeAt = parseIsoTime(c.at);
        const auto made = c.madeAt;
        const IterationWindow* owner = nullptr;
        const std::string& job = c.clipJob.empty() ? c.job : c.clipJob; // a kept moment of a clip goes where the clip went
        if (const auto a = attached.find(job); a != attached.end()) {
            for (const IterationWindow& w : windows) {
                if (w.id == a->second.iteration) {
                    owner = &w;
                    c.moment = a->second.moment;
                    c.momentTime = a->second.time;
                    c.title = c.keptAt ? momentTitle(a->second.moment, *c.keptAt) : a->second.moment;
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
        if (const auto s = sources.find(job); s != sources.end() && c.author.empty()) {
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
    // ADR-2420: an agent's own previews, in the iteration that asked for them.
    for (const ResultCard& a : agentCards) {
        if (filter == ResultFilter::Clips) {
            continue;
        }
        bool placed = false;
        for (ResultGroup& g : groups) {
            if (!a.iteration.empty() && g.iteration == a.iteration) {
                g.cards.push_back(a);
                g.cards.back().madeAt = parseIsoTime(a.at);
                placed = true;
                break;
            }
        }
        if (!placed && a.reference) {
            other.cards.push_back(a); // a reference kept before any iteration here, or from an earlier session
            other.cards.back().madeAt = parseIsoTime(a.at);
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
        if (a.madeAt && b.madeAt && *a.madeAt != *b.madeAt) {
            return *a.madeAt > *b.madeAt;
        }
        return a.job > b.job;
    };
    for (ResultGroup& g : groups) {
        std::stable_sort(g.cards.begin(), g.cards.end(), newestFirst);
    }
    return groups;
}

namespace {

// The local calendar day, as a number that changes at local midnight.
long localDay(std::chrono::system_clock::time_point now) {
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
    localtime_r(&t, &local);
    return (local.tm_year + 1900) * 1000L + local.tm_yday;
}

void addCard(std::string& key, const ResultCard& c) {
    key += fmt::format("{}|{}|{}|{}|{}|{}|{}|{}|{}\n", c.job, c.title, c.at, c.iteration, c.image, c.video, c.author,
                       c.present, c.current);
}

} // namespace

const std::vector<ResultGroup>& ResultGroupCache::get(const Inputs& in, const std::function<std::vector<ResultCard>()>& cards) {
    static const std::map<std::string, std::string> noSources;
    static const std::map<std::string, ResultAttachment> noAttached;
    static const std::vector<ResultCard> noCards;
    static const std::vector<IterationWindow> noWindows;
    const auto& windows = in.windows != nullptr ? *in.windows : noWindows;
    const auto& sources = in.sources != nullptr ? *in.sources : noSources;
    const auto& attached = in.attached != nullptr ? *in.attached : noAttached;
    const auto& agentCards = in.agentCards != nullptr ? *in.agentCards : noCards;

    std::string key = fmt::format("{}/{}/{}\n", in.outputsRevision, static_cast<int>(in.filter), localDay(in.now));
    for (const IterationWindow& w : windows) {
        key += fmt::format("w{}|{}|{}|{}\n", w.id, w.n, w.from.time_since_epoch().count(),
                           w.to ? w.to->time_since_epoch().count() : -1);
    }
    for (const auto& [job, who] : sources) {
        key += fmt::format("s{}|{}\n", job, who);
    }
    for (const auto& [job, a] : attached) {
        key += fmt::format("a{}|{}|{}|{}\n", job, a.iteration, a.moment, a.time);
    }
    for (const ResultCard& c : agentCards) {
        addCard(key, c);
    }
    if (have_ && key == key_) {
        return groups_;
    }
    groups_ = groupResults(cards(), windows, in.filter, sources, attached, agentCards);
    key_ = std::move(key);
    have_ = true;
    ++regroups_;
    return groups_;
}

} // namespace avgen::ui::workspace
