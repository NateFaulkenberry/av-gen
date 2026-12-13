// ADR-2665: the selectable text flow's layout, hit-testing and ranges (kit/text_flow_logic), with a fixed-width measure
// so positions are exact: every byte is 10 pt in the body and strong faces and 8 pt in mono.

#include "ui/kit/text_flow_logic.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::ui::kit;

namespace {

float fixed(FlowFace face, std::string_view s) {
    return static_cast<float>(s.size()) * (face == FlowFace::Mono ? 8.0f : 10.0f);
}
const FlowMeasure kMeasure = fixed;

FlowMetrics metrics() {
    FlowMetrics m;
    m.lineHeight = 10.0f;
    m.lineGap = 2.0f;
    m.blockGap = 4.0f;
    m.bulletIndent = 20.0f;
    m.codePad = 5.0f;
    return m;
}

FlowBlock para(std::string text, FlowBlockKind kind = FlowBlockKind::Paragraph) {
    FlowBlock b;
    b.kind = kind;
    b.spans.push_back({std::move(text), false, false});
    return b;
}

} // namespace

TEST_CASE("A reply is one text: blocks joined by a newline, each run at its place", "[ui][kit][textflow][adr2665]") {
    const FlowLayout L = layoutFlow({para("Two words"), para("one", FlowBlockKind::Bullet)}, 400.0f, metrics(), kMeasure);
    CHECK(L.text == "Two words\none");
    REQUIRE(L.runs.size() == 3);
    CHECK(L.runs[0].x == 0.0f);
    CHECK(L.runs[1].x == 40.0f); // "Two " is 4 bytes
    CHECK(L.runs[2].x == 20.0f); // the bullet's indent
    CHECK(L.runs[2].y == 14.0f); // line 10 + block gap 4
    REQUIRE(L.bullets.size() == 1);
    CHECK(L.bullets[0].y == 14.0f);
    CHECK(L.height == 24.0f);
    REQUIRE(L.blocks.size() == 2);
    CHECK(L.blocks[1].kind == FlowBlockKind::Bullet);
}

TEST_CASE("Words wrap at the width; a word wider than the line keeps its own line", "[ui][kit][textflow][adr2665]") {
    const FlowLayout L = layoutFlow({para("aaa bbb ccccccccccccc")}, 75.0f, metrics(), kMeasure);
    REQUIRE(L.runs.size() == 3);
    CHECK(L.runs[1].y == 0.0f); // "aaa " is 40 and "bbb" ends at 70 <= 75: the same line
    CHECK(L.runs[1].x == 40.0f);
    CHECK(L.runs[2].y == 12.0f); // too long for what is left, and for any line: its own
    CHECK(L.runs[2].x == 0.0f);
}

TEST_CASE("Inline code and strong keep their faces; a code block is boxed and keeps its lines",
          "[ui][kit][textflow][adr2665]") {
    FlowBlock mixed;
    mixed.spans = {{"see ", false, false}, {"fogColor", true, false}, {" now", false, true}};
    FlowBlock code;
    code.kind = FlowBlockKind::Code;
    code.spans = {{"a = 1\n  b", false, false}};
    const FlowLayout L = layoutFlow({mixed, code}, 400.0f, metrics(), kMeasure);
    CHECK(L.text == "see fogColor now\na = 1\n  b");
    REQUIRE(L.runs.size() >= 3);
    CHECK(L.runs[1].face == FlowFace::Mono);
    CHECK(L.runs[1].code);
    CHECK(L.runs[2].face == FlowFace::Strong);
    REQUIRE(L.boxes.size() == 1);
    CHECK(L.boxes[0].y == 14.0f);
    CHECK(L.boxes[0].h == 5.0f + 10.0f + 2.0f + 10.0f + 5.0f);
    CHECK(L.height == L.boxes[0].y + L.boxes[0].h);
}

TEST_CASE("Hit-testing: the nearer gap between characters, line by line, clamped at the ends",
          "[ui][kit][textflow][adr2665]") {
    const FlowLayout L = layoutFlow({para("abc def"), para("ghi")}, 400.0f, metrics(), kMeasure);
    CHECK(hitTest(L, 4.0f, 5.0f, kMeasure) == 0);  // nearer the left of "a"
    CHECK(hitTest(L, 6.0f, 5.0f, kMeasure) == 1);  // nearer the right of "a"
    CHECK(hitTest(L, 45.0f, 5.0f, kMeasure) == 4); // inside "d"'s left half
    CHECK(hitTest(L, 900.0f, 5.0f, kMeasure) == 7); // past the line: its end
    CHECK(hitTest(L, 15.0f, 20.0f, kMeasure) == 9); // second block, "g|h|i": between g and h is offset 9
    CHECK(hitTest(L, 5.0f, -3.0f, kMeasure) == 0);
    CHECK(hitTest(L, 5.0f, 99.0f, kMeasure) == L.text.size());
}

TEST_CASE("Ranges copy as read: bullets whose start is selected get \"- \"", "[ui][kit][textflow][adr2665]") {
    const FlowLayout L =
        layoutFlow({para("List:"), para("one", FlowBlockKind::Bullet), para("two", FlowBlockKind::Bullet)}, 400.0f,
                   metrics(), kMeasure);
    CHECK(L.text == "List:\none\ntwo");
    CHECK(rangeText(L, 0, L.text.size()) == "List:\n- one\n- two");
    CHECK(rangeText(L, L.text.size(), 0) == "List:\n- one\n- two"); // either direction
    CHECK(rangeText(L, 7, 9) == "ne");                               // inside a bullet: no marker
}

TEST_CASE("Double-click takes a word, triple-click a block; UTF-8 is never split", "[ui][kit][textflow][adr2665]") {
    const FlowLayout L = layoutFlow({para("fog's colour, caf\xc3\xa9"), para("next")}, 400.0f, metrics(), kMeasure);
    CHECK(wordAt(L, 1) == std::pair<std::size_t, std::size_t>{0, 5}); // "fog's"
    CHECK(wordAt(L, 12) == std::pair<std::size_t, std::size_t>{6, 12});  // just past "colour": that word
    CHECK(wordAt(L, 13) == std::pair<std::size_t, std::size_t>{13, 14}); // a space alone
    CHECK(wordAt(L, 15) == std::pair<std::size_t, std::size_t>{14, 19}); // "café" with its two-byte é
    CHECK(blockAt(L, 3) == std::pair<std::size_t, std::size_t>{0, 19});
    CHECK(blockAt(L, 21) == std::pair<std::size_t, std::size_t>{20, 24});
    // A hit inside the two-byte é lands on a character boundary.
    const std::size_t at = hitTest(L, 180.0f, 5.0f, kMeasure);
    CHECK((at == 17 || at == 19));
}
