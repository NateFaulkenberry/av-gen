#include "ui/kit/text_flow_logic.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::ui::kit {

namespace {

bool continuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }
bool wordByte(char c) {
    const auto u = static_cast<unsigned char>(c);
    return u >= 0x80 || (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' ||
           u == '\'';
}

struct Cursor {
    FlowLayout& out;
    const FlowMetrics& m;
    const FlowMeasure& measure;
    float left = 0.0f;  // the line's start
    float right = 0.0f; // the wrap edge
    float x = 0.0f;
    float y = 0.0f;

    int link = -1; // of the span being laid out
    bool gone = false;

    void newline() {
        x = left;
        y += m.lineHeight + m.lineGap;
    }
    // Lays out `text` (no '\n') word by word in `face`, wrapping at `right`.
    void words(std::string_view text, FlowFace face, bool code) {
        while (!text.empty()) {
            std::size_t end = 0;
            while (end < text.size() && text[end] != ' ') {
                ++end;
            }
            std::size_t spaces = end;
            while (spaces < text.size() && text[spaces] == ' ') {
                ++spaces;
            }
            const std::string_view word = text.substr(0, end);
            const std::string_view piece = text.substr(0, spaces);
            const float w = measure(face, word);
            // Punctuation written against the word before it (the comma after a name) stays with it.
            const bool attached = !out.text.empty() && out.text.back() != ' ' && out.text.back() != '\n' &&
                                  !word.empty() && word.find_first_not_of(".,;:!?)]}\"'") == std::string_view::npos;
            if (x > left && x + w > right && !attached) {
                newline();
            }
            FlowRun r;
            r.face = face;
            r.code = code && !word.empty();
            r.x = x;
            r.y = y;
            r.width = measure(face, piece);
            r.begin = out.text.size();
            out.text.append(piece);
            r.end = out.text.size();
            r.link = word.empty() ? -1 : link;
            r.gone = !word.empty() && gone;
            out.runs.push_back(r);
            x += r.width;
            text.remove_prefix(spaces);
        }
    }
};

} // namespace

FlowLayout layoutFlow(const std::vector<FlowBlock>& blocks, float width, const FlowMetrics& m,
                      const FlowMeasure& measure) {
    FlowLayout out;
    out.width = width;
    out.lineHeight = m.lineHeight;
    Cursor c{out, m, measure};
    float y = 0.0f;
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
        const FlowBlock& b = blocks[bi];
        if (bi > 0) {
            out.text.push_back('\n');
            y += m.blockGap;
        }
        FlowLayout::Block range;
        range.begin = out.text.size();
        range.kind = b.kind;
        if (b.kind == FlowBlockKind::Code) {
            const float top = y;
            c.left = m.codePad;
            c.right = std::max(m.codePad + 10.0f, width - m.codePad);
            c.x = c.left;
            c.y = y + m.codePad;
            const std::string code = b.spans.empty() ? std::string() : b.spans.front().text;
            std::string_view rest = code;
            bool firstLine = true;
            while (true) {
                const std::size_t nl = rest.find('\n');
                if (!firstLine) {
                    out.text.push_back('\n');
                    c.newline();
                }
                firstLine = false;
                c.words(rest.substr(0, nl), FlowFace::Mono, false);
                if (nl == std::string_view::npos) {
                    break;
                }
                rest.remove_prefix(nl + 1);
            }
            y = c.y + m.lineHeight + m.codePad;
            out.boxes.push_back({0.0f, top, width, y - top});
        } else {
            c.left = b.kind == FlowBlockKind::Bullet ? m.bulletIndent : 0.0f;
            c.right = std::max(c.left + 10.0f, width);
            c.x = c.left;
            c.y = y;
            if (b.kind == FlowBlockKind::Bullet) {
                out.bullets.push_back({0.0f, y});
            }
            for (const FlowSpan& s : b.spans) {
                const FlowFace face = s.code ? FlowFace::Mono
                                      : (s.strong || b.kind == FlowBlockKind::Heading) ? FlowFace::Strong
                                                                                        : FlowFace::Body;
                c.link = -1;
                if (!s.link.empty()) {
                    c.link = static_cast<int>(out.links.size());
                    out.links.push_back(s.link);
                }
                c.gone = s.gone;
                std::string_view rest = s.text;
                while (true) {
                    const std::size_t nl = rest.find('\n');
                    c.words(rest.substr(0, nl), face, s.code);
                    if (nl == std::string_view::npos) {
                        break;
                    }
                    out.text.push_back('\n');
                    c.newline();
                    rest.remove_prefix(nl + 1);
                }
            }
            y = c.y + m.lineHeight;
            c.link = -1;
            c.gone = false;
        }
        range.end = out.text.size();
        out.blocks.push_back(range);
    }
    out.height = y;
    return out;
}

float caretX(const FlowLayout& layout, const FlowRun& run, std::size_t at, const FlowMeasure& measure) {
    at = std::clamp(at, run.begin, run.end);
    return run.x + measure(run.face, std::string_view(layout.text).substr(run.begin, at - run.begin));
}

std::size_t hitTest(const FlowLayout& layout, float x, float y, const FlowMeasure& measure) {
    if (layout.runs.empty() || y < 0.0f) {
        return 0;
    }
    if (y > layout.height) {
        return layout.text.size();
    }
    // The line whose middle is nearest.
    float bestY = layout.runs.front().y;
    float bestD = std::numeric_limits<float>::max();
    for (const FlowRun& r : layout.runs) {
        const float d = std::fabs(y - (r.y + layout.lineHeight * 0.5f));
        if (d < bestD) {
            bestD = d;
            bestY = r.y;
        }
    }
    const FlowRun* first = nullptr;
    const FlowRun* last = nullptr;
    for (const FlowRun& r : layout.runs) {
        if (r.y != bestY) {
            continue;
        }
        if (first == nullptr) {
            first = &r;
        }
        last = &r;
        if (x >= r.x && x < r.x + r.width) {
            // The nearer character boundary inside this run.
            std::size_t at = r.begin;
            float prevX = r.x;
            while (at < r.end) {
                std::size_t next = at + 1;
                while (next < r.end && continuation(layout.text[next])) {
                    ++next;
                }
                const float nextX = caretX(layout, r, next, measure);
                if (x < nextX) {
                    return (x - prevX) <= (nextX - x) ? at : next;
                }
                prevX = nextX;
                at = next;
            }
            return r.end;
        }
    }
    if (first == nullptr) {
        return 0;
    }
    if (x < first->x) {
        return first->begin;
    }
    // Past the line's end: before its trailing spaces' line break, i.e. the end of the last run.
    std::size_t end = last->end;
    while (end > last->begin && layout.text[end - 1] == ' ') {
        --end;
    }
    return end;
}

std::string rangeText(const FlowLayout& layout, std::size_t a, std::size_t b) {
    if (a > b) {
        std::swap(a, b);
    }
    a = std::min(a, layout.text.size());
    b = std::min(b, layout.text.size());
    std::string out;
    std::size_t at = a;
    for (const FlowLayout::Block& blk : layout.blocks) {
        if (blk.kind != FlowBlockKind::Bullet || blk.begin < a || blk.begin >= b) {
            continue;
        }
        out.append(layout.text, at, blk.begin - at);
        out += "- ";
        at = blk.begin;
    }
    out.append(layout.text, at, b - at);
    return out;
}

std::pair<std::size_t, std::size_t> wordAt(const FlowLayout& layout, std::size_t at) {
    const std::string& t = layout.text;
    if (t.empty()) {
        return {0, 0};
    }
    at = std::min(at, t.size() - 1);
    if (!wordByte(t[at]) && at > 0 && wordByte(t[at - 1])) {
        --at; // just past a word's end: that word
    }
    if (!wordByte(t[at])) {
        std::size_t end = at + 1;
        while (end < t.size() && continuation(t[end])) {
            ++end;
        }
        return {at, end};
    }
    std::size_t a = at;
    while (a > 0 && wordByte(t[a - 1])) {
        --a;
    }
    std::size_t b = at;
    while (b < t.size() && wordByte(t[b])) {
        ++b;
    }
    return {a, b};
}

std::pair<std::size_t, std::size_t> blockAt(const FlowLayout& layout, std::size_t at) {
    for (const FlowLayout::Block& blk : layout.blocks) {
        if (at >= blk.begin && at <= blk.end) {
            return {blk.begin, blk.end};
        }
    }
    return {0, layout.text.size()};
}

} // namespace avgen::ui::kit
