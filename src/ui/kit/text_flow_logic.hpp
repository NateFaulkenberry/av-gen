#pragma once

// ADR-2665: a selectable text flow. A reply is laid out once as runs of words in three faces (body, strong, mono) and
// drawn by the kit, so one drag selects across its paragraphs, headings, bullets and code, a double-click takes a
// word and a triple-click a block, and the inline bold and `code` styling stays. This half is ImGui-free: layout
// with an injected measure, hit-testing, ranges to text, word and block boundaries. kit/text_flow draws it.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::kit {

enum class FlowFace : std::uint8_t { Body, Strong, Mono };
enum class FlowBlockKind : std::uint8_t { Paragraph, Heading, Bullet, Code };

struct FlowSpan {
    std::string text;
    bool code = false;
    bool strong = false;
    std::string link; // what a click on it opens ("" for plain text)
    bool gone = false; // crossed out and dimmed: it named something that is no longer there
};
struct FlowBlock {
    FlowBlockKind kind = FlowBlockKind::Paragraph;
    std::vector<FlowSpan> spans; // Code: one span, its lines verbatim
};

struct FlowMetrics {
    float lineHeight = 13.0f;  // one line of text
    float lineGap = 3.0f;      // between wrapped lines of one block
    float blockGap = 6.0f;     // between blocks
    float bulletIndent = 14.0f;
    float codePad = 6.0f;      // a code block's inset on every side
};

// One laid-out piece: a word with the spaces after it, in one face, at (x, y) from the flow's top-left. [begin, end)
// is its byte range in FlowLayout::text.
struct FlowRun {
    FlowFace face = FlowFace::Body;
    bool code = false; // an inline `code` span: drawn on a raised chip
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    std::size_t begin = 0;
    std::size_t end = 0;
    int link = -1;     // index into FlowLayout::links
    bool gone = false;
};
struct FlowBox { // a code block's background
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};
struct FlowMark { // a bullet's dot, drawn in the gutter; not part of the text
    float x = 0.0f, y = 0.0f;
};

struct FlowLayout {
    std::string text;                                       // the plain text: what is copied
    std::vector<FlowRun> runs;                              // in text order
    std::vector<std::string> links;                         // the runs' link targets
    struct Block {
        std::size_t begin = 0, end = 0; // byte range in `text`
        FlowBlockKind kind = FlowBlockKind::Paragraph;
    };
    std::vector<Block> blocks;
    std::vector<FlowBox> boxes;
    std::vector<FlowMark> bullets;
    float width = 0.0f;
    float height = 0.0f;
    float lineHeight = 13.0f;
};

// Width of `text` drawn in `face`.
using FlowMeasure = std::function<float(FlowFace, std::string_view)>;

// Blocks are joined by "\n" in the plain text; a bullet's text is its words (the dot is drawn, not copied: copied
// lists read "- item"); a code block keeps its lines.
[[nodiscard]] FlowLayout layoutFlow(const std::vector<FlowBlock>& blocks, float width, const FlowMetrics& m,
                                    const FlowMeasure& measure);

// The byte offset nearest (x, y): above the flow is 0, below it is the end, between two characters is the nearer gap.
[[nodiscard]] std::size_t hitTest(const FlowLayout& layout, float x, float y, const FlowMeasure& measure);
// The x of byte offset `at` inside `run` (from the flow's left).
[[nodiscard]] float caretX(const FlowLayout& layout, const FlowRun& run, std::size_t at, const FlowMeasure& measure);

// [a, b) ordered; the text between, as copied. A selection that covers whole bullet lines gives them "- ".
[[nodiscard]] std::string rangeText(const FlowLayout& layout, std::size_t a, std::size_t b);
// The word (letters, digits, and any non-ASCII) around `at`, or the single other character there.
[[nodiscard]] std::pair<std::size_t, std::size_t> wordAt(const FlowLayout& layout, std::size_t at);
[[nodiscard]] std::pair<std::size_t, std::size_t> blockAt(const FlowLayout& layout, std::size_t at);

} // namespace avgen::ui::kit
