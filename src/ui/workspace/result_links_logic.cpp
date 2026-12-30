#include "ui/workspace/result_links_logic.hpp"

#include <algorithm>
#include <functional>

namespace avgen::ui::workspace {

namespace {

// The marks `markResultLinks` leaves: kOpen target kMiddle label kClose.
constexpr char kOpen = '\x01';
constexpr char kMiddle = '\x02';
constexpr char kClose = '\x03';

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

// The bytes a name cannot run across: spaces, brackets, quotes, list punctuation, and typographic dashes and quotes
// (U+2013..U+2026, three bytes from E2 80). Returns the separator's length at `i`, 0 for none.
std::size_t separatorAt(std::string_view s, std::size_t i) {
    constexpr std::string_view kSeparators = " \t\n\r()[]{}<>\"'`,;:!?*|=\x01\x02\x03";
    if (kSeparators.find(s[i]) != std::string_view::npos) {
        return 1;
    }
    if (i + 2 < s.size() && static_cast<unsigned char>(s[i]) == 0xE2 && static_cast<unsigned char>(s[i + 1]) == 0x80) {
        return 3;
    }
    return 0;
}

bool hasSeparator(std::string_view s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (separatorAt(s, i) != 0) {
            return true;
        }
    }
    return false;
}

// `token` without a leading "./" and without the dots and slashes that end a sentence or name a folder.
std::string_view trimmed(std::string_view token) {
    if (token.starts_with("./")) {
        token.remove_prefix(2);
    }
    while (!token.empty() && (token.back() == '.' || token.back() == '/')) {
        token.remove_suffix(1);
    }
    return token;
}

std::string_view fileName(std::string_view path) {
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string decoded(std::string_view target) {
    if (target.starts_with("file://")) {
        target.remove_prefix(7);
    }
    std::string out;
    for (std::size_t i = 0; i < target.size(); ++i) {
        if (target.compare(i, 3, "%20") == 0) {
            out += ' ';
            i += 2;
        } else {
            out += target[i];
        }
    }
    return std::string(trimmed(out));
}

struct Found {
    std::size_t begin = 0;
    std::size_t end = 0;
    const ResultNames::Entry* entry = nullptr;
};

// The first name at or after `from`.
Found nextName(std::string_view text, const std::string& low, std::size_t from, const ResultNames& names) {
    Found best;
    // Names with spaces are looked for as written, bounded by separators or the sentence's full stop.
    for (const std::string& name : names.spaced()) {
        for (std::size_t at = low.find(name, from); at != std::string::npos; at = low.find(name, at + 1)) {
            std::size_t after = at + name.size();
            const bool starts = at == 0 || separatorAt(text, at - 1) != 0 ||
                                (at >= 3 && separatorAt(text, at - 3) == 3);
            if (after < text.size() && text[after] == '.') {
                ++after;
            }
            if (starts && (after >= text.size() || separatorAt(text, after) != 0)) {
                if (best.entry == nullptr || at < best.begin) {
                    best = {at, at + name.size(), names.find(name)};
                }
                break;
            }
        }
    }
    for (std::size_t i = from; i < text.size() && (best.entry == nullptr || i < best.begin);) {
        if (const std::size_t n = separatorAt(text, i); n != 0) {
            i += n;
            continue;
        }
        std::size_t end = i;
        while (end < text.size() && separatorAt(text, end) == 0) {
            ++end;
        }
        const std::string_view token = text.substr(i, end - i);
        const std::string_view name = trimmed(token);
        if (const ResultNames::Entry* e = name.empty() ? nullptr : names.find(name)) {
            const auto begin = static_cast<std::size_t>(name.data() - text.data());
            // A folder's closing slash goes with its name.
            std::size_t stop = begin + name.size();
            if (stop < text.size() && text[stop] == '/') {
                ++stop;
            }
            return {token.starts_with("./") ? i : begin, stop, e};
        }
        i = end;
    }
    return best;
}

std::string shownName(std::string_view written) {
    const std::string_view name = trimmed(written);
    return std::string(fileName(name));
}

} // namespace

void ResultNames::add(const std::string& name, const Candidate& c) {
    if (name.empty()) {
        return;
    }
    const auto [it, fresh] = names_.try_emplace(lower(name), c);
    if (fresh) {
        return;
    }
    Candidate& had = it->second;
    if (had.entry.gone != c.entry.gone ? had.entry.gone : c.made > had.made) {
        had = c;
    }
}

void ResultNames::addWhole(const std::filesystem::path& file, const std::filesystem::path& folder, const Candidate& c) {
    add(file.generic_string(), c);
    if (former_.empty() || !file.is_absolute() || folder.empty()) {
        return;
    }
    const std::filesystem::path inside = file.lexically_relative(folder);
    if (inside.empty() || *inside.begin() == "..") {
        return;
    }
    for (const std::filesystem::path& was : former_) {
        add((was / inside).generic_string(), c);
    }
}

void ResultNames::addFile(const std::filesystem::path& file, const std::filesystem::path& folder, const Candidate& c) {
    if (file.empty()) {
        return;
    }
    addWhole(file, folder, c);
    std::string rel = file.generic_string();
    if (file.is_absolute() && !folder.empty()) {
        const std::string inside = file.lexically_relative(folder).generic_string();
        rel = inside.empty() || inside.starts_with("..") ? file.filename().generic_string() : inside;
    }
    // Every ending of the project path: "renders/step2/a.png", "step2/a.png", "a.png".
    for (std::size_t at = 0;;) {
        add(rel.substr(at), c);
        const std::size_t slash = rel.find('/', at);
        if (slash == std::string::npos) {
            break;
        }
        at = slash + 1;
    }
}

ResultNames ResultNames::build(const std::vector<ResultGroup>& groups, const std::filesystem::path& projectFolder,
                               const std::vector<std::string>& known, const std::vector<std::filesystem::path>& former) {
    ResultNames out;
    out.former_ = former;
    for (const std::string& k : known) {
        const std::filesystem::path p(k);
        Candidate c;
        c.entry.gone = true;
        out.addFile(p.is_absolute() || projectFolder.empty() ? p : projectFolder / p, projectFolder, c);
    }
    for (const ResultGroup& g : groups) {
        for (const ResultCard& card : g.cards) {
            Candidate c;
            c.entry.job = card.job;
            c.entry.gone = !card.present;
            c.made = card.madeAt.value_or(std::chrono::system_clock::time_point{});
            const std::filesystem::path image(card.image);
            const std::filesystem::path video(card.video);
            out.addFile(image, projectFolder, c);
            out.addFile(video, projectFolder, c);
            for (const std::string& was : card.originals) {
                out.addFile(was, projectFolder, c);
            }
            // A render kept as a folder of frames (or one picture in its own folder) is also named by that folder.
            const std::filesystem::path first =
                !card.originals.empty() ? std::filesystem::path(card.originals.front()) : image.empty() ? video : image;
            if (first.filename().generic_string().starts_with("frame_")) {
                const std::filesystem::path dir = first.parent_path();
                const std::string inside = dir.lexically_relative(projectFolder).generic_string();
                if (!inside.empty() && !inside.starts_with("..") && inside.find('/') != std::string::npos) {
                    out.add(inside, c);
                    out.addWhole(dir, projectFolder, c);
                }
                // The bare folder name only when it cannot be an ordinary word.
                if (const std::string bare = dir.filename().generic_string(); bare.find('_') != std::string::npos) {
                    out.add(bare, c);
                }
            }
        }
    }
    std::uint64_t h = out.names_.size();
    const std::hash<std::string> hs;
    for (const auto& [name, c] : out.names_) {
        h += (hs(name) * 31 + hs(c.entry.job)) * (c.entry.gone ? 3u : 1u); // independent of the map's order
        if (hasSeparator(name)) {
            out.spaced_.push_back(name);
        }
    }
    std::sort(out.spaced_.begin(), out.spaced_.end(), [](const std::string& a, const std::string& b) {
        return a.size() != b.size() ? a.size() > b.size() : a < b;
    });
    out.revision_ = h;
    return out;
}

const ResultNames::Entry* ResultNames::find(std::string_view name) const {
    const auto it = names_.find(lower(name));
    return it == names_.end() ? nullptr : &it->second.entry;
}

std::string markResultLinks(std::string_view text, const ResultNames& names) {
    std::string out;
    std::size_t done = 0;
    bool fenced = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((i == 0 || text[i - 1] == '\n') && text.substr(i, text.find('\n', i) - i).find("```") != std::string_view::npos) {
            fenced = !fenced;
        }
        if (fenced || text[i] != '[') {
            continue;
        }
        const std::size_t mid = text.find("](", i + 1);
        if (mid == std::string_view::npos || text.substr(i + 1, mid - i - 1).find_first_of("[\n") != std::string_view::npos) {
            continue;
        }
        const std::size_t close = text.find(')', mid + 2);
        if (close == std::string_view::npos || text.substr(mid, close - mid).find('\n') != std::string_view::npos) {
            continue;
        }
        std::string label(text.substr(i + 1, mid - i - 1));
        std::erase(label, '`');
        for (std::size_t at = label.find("**"); at != std::string::npos; at = label.find("**")) {
            label.erase(at, 2);
        }
        std::string target = decoded(text.substr(mid + 2, close - mid - 2));
        if (names.find(target) == nullptr) {
            continue;
        }
        // An image's "!" goes with it.
        const std::size_t begin = i > 0 && text[i - 1] == '!' ? i - 1 : i;
        out.append(text.substr(done, begin - done));
        if (names.find(label) != nullptr || label.empty()) {
            label = shownName(label.empty() ? target : label);
        }
        out += kOpen + target + kMiddle + label + kClose;
        done = close + 1;
        i = close;
    }
    out.append(text.substr(done));
    return out;
}

bool linkResults(std::vector<kit::FlowBlock>& blocks, const ResultNames& names, bool partial) {
    bool any = false;
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
        kit::FlowBlock& block = blocks[bi];
        if (block.kind == kit::FlowBlockKind::Code || names.empty()) {
            continue;
        }
        std::vector<kit::FlowSpan> spans;
        for (std::size_t si = 0; si < block.spans.size(); ++si) {
            const kit::FlowSpan& span = block.spans[si];
            const std::string_view text = span.text;
            const std::string low = lower(text);
            const bool growing = partial && bi + 1 == blocks.size() && si + 1 == block.spans.size();
            std::size_t done = 0;
            const auto plain = [&](std::size_t to) {
                if (to > done) {
                    kit::FlowSpan p = span;
                    p.text = std::string(text.substr(done, to - done));
                    spans.push_back(std::move(p));
                }
            };
            const auto linked = [&](std::string shown, const ResultNames::Entry& e) {
                kit::FlowSpan l = span;
                l.text = std::move(shown);
                l.link = e.gone ? std::string() : e.job;
                l.gone = e.gone;
                spans.push_back(std::move(l));
                any = true;
            };
            std::size_t at = 0;
            while (at < text.size()) {
                const std::size_t mark = text.find(kOpen, at);
                const Found f = nextName(text.substr(0, std::min(mark, text.size())), low, at, names);
                if (f.entry != nullptr) {
                    if (growing && f.end >= text.size()) {
                        break; // the word may not be finished
                    }
                    plain(f.begin);
                    linked(shownName(text.substr(f.begin, f.end - f.begin)), *f.entry);
                    done = at = f.end;
                    continue;
                }
                if (mark == std::string_view::npos) {
                    break;
                }
                const std::size_t middle = text.find(kMiddle, mark);
                const std::size_t close = text.find(kClose, mark);
                if (middle == std::string_view::npos || close == std::string_view::npos) {
                    at = mark + 1;
                    continue;
                }
                const ResultNames::Entry* e = names.find(text.substr(mark + 1, middle - mark - 1));
                plain(mark);
                if (e != nullptr) {
                    linked(std::string(text.substr(middle + 1, close - middle - 1)), *e);
                }
                done = at = close + 1;
            }
            plain(text.size());
        }
        block.spans = std::move(spans);
    }
    return any;
}

} // namespace avgen::ui::workspace
