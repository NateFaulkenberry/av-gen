// ADR-3430: the text, links and pictures of a web page from its bytes. No network: every page here is made up.

#include "assets/web_page.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <random>
#include <string>
#include <vector>

using namespace avgen;

namespace {

constexpr const char* kHere = "https://example.org/a/page.html?q=1";

std::expected<assets::WebPage, std::string> tryRead(const std::string& body, const std::string& type = "text/html", const std::string& url = kHere) {
    return assets::readWebPage({reinterpret_cast<const std::uint8_t*>(body.data()), body.size()}, type, url);
}
assets::WebPage read(const std::string& body, const std::string& type = "text/html", const std::string& url = kHere) {
    auto page = tryRead(body, type, url);
    INFO((page ? std::string() : page.error()));
    REQUIRE(page.has_value());
    return std::move(*page);
}
std::string textOf(const assets::WebPage& page) {
    std::string out;
    for (const assets::WebPagePiece& p : page.pieces) {
        out += p.before + p.text;
    }
    return out;
}
std::string text(const std::string& body, const std::string& type = "text/html") { return textOf(read(body, type)); }

std::vector<std::string> links(const assets::WebPage& page) {
    std::vector<std::string> out;
    for (const assets::WebPagePiece& p : page.pieces) {
        for (const assets::WebPageLink& l : p.links) {
            out.push_back(l.text + "|" + l.url);
        }
    }
    return out;
}
std::vector<assets::WebPageImage> images(const assets::WebPage& page) {
    std::vector<assets::WebPageImage> out;
    for (const assets::WebPagePiece& p : page.pieces) {
        out.insert(out.end(), p.images.begin(), p.images.end());
    }
    return out;
}
using Lines = std::vector<std::string>;

bool validUtf8(const std::string& s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const std::size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (n == 0 || i + n > s.size()) {
            return false;
        }
        for (std::size_t k = 1; k < n; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += n;
    }
    return true;
}

// What holds for any bytes at all.
void holdsItsLimits(const assets::WebPage& page) {
    bool good = validUtf8(page.title) && page.title.size() <= 310 && page.image.size() <= assets::kWebAddress &&
                page.pieces.size() <= assets::kWebPagePieces + assets::kWebPageLinks;
    std::size_t l = 0, g = 0;
    const auto address = [](const std::string& u) {
        return u.size() <= assets::kWebAddress && validUtf8(u) && (u.starts_with("https://") || u.starts_with("http://"));
    };
    for (const assets::WebPagePiece& p : page.pieces) {
        good = good && validUtf8(p.text) && p.text.size() <= assets::kWebPiece + 260 && p.links.size() <= assets::kWebPieceLinks &&
               p.images.size() <= assets::kWebPieceImages;
        l += p.links.size();
        g += p.images.size();
        good = good && std::ranges::all_of(p.links, [&](const auto& x) { return address(x.url) && validUtf8(x.text) && x.text.size() <= 170; });
        good = good && std::ranges::all_of(p.images, [&](const auto& x) { return address(x.url) && validUtf8(x.alt) && x.alt.size() <= 310; });
    }
    CHECK(good);
    CHECK(l <= assets::kWebPageLinks);
    CHECK(g <= assets::kWebPageImages);
}

std::string many(std::string_view a, std::size_t bytes) {
    std::string out;
    out.reserve(bytes + a.size());
    while (out.size() < bytes) {
        out += a;
    }
    return out;
}

} // namespace

TEST_CASE("A web page's text comes in order, with its headings, lists, tables and code", "[web-page]") {
    const assets::WebPage page = read("<!doctype html><html><head><title> Moss &amp;\n stone </title><style>p{color:red}</style></head><body>"
                                      "<h1>Moss <b>stone</b></h1><p>First   para,\ncaf&eacute; &lt;b&gt; &#8212; 1 < 2.<p>Second<br>line"
                                      "<ul><li>One<li><p>Two</p><ul><li>Deep</ul><li>Three</ul><p>Then<ol start=4><li>four<li>five</ol>"
                                      "<table><tr><th>Name<th>Height<tr><td>Oak<td><p>20 m</p><p>or so</p></table>"
                                      "<pre><code>int a = 1;\n  if (a &lt; 2) {}\n</code></pre><h3>End</h3>");
    CHECK(page.title == "Moss & stone");
    CHECK(textOf(page) == "# Moss stone\n\nFirst para, caf\xC3\xA9 <b> \xE2\x80\x94 1 < 2.\n\nSecond\nline\n\n- One\n- Two\n  - Deep\n- Three\n\n"
                          "Then\n\n4. four\n5. five\nName | Height\nOak | 20 m or so\n\n```\nint a = 1;\n  if (a < 2) {}\n```\n\n### End");
    CHECK_FALSE(page.scripts);
    CHECK_FALSE(page.cut);
}

TEST_CASE("Text a person would not see is left out of a web page", "[web-page][security]") {
    // Each hides the word SECRET, in a way of its own, between two that show.
    for (const std::string& hidden : {
             "<!-- SECRET -->", "<!-- > SECRET -- > SECRET --!>", "<!SECRET>", "<?php SECRET ?>", "</ SECRET>", "<script>SECRET</script>",
             "<SCRIPT type=x>'</div>' SECRET</ScRiPt >", "<style>SECRET</style>", "<template><p>SECRET</p></template>", "<noscript><p>SECRET</noscript>",
             "<div hidden>SECRET</div>", "<div HIDDEN=''><div>x</div>SECRET</div>", "<div style=\"display:none\">SECRET</div>",
             "<span style='color:red; DISPLAY : NONE !important'>SECRET</span>", "<div style='visibility:hidden'><p>SECRET</p></div>",
             "<i style='font-size:0px'>SECRET</i>", "<div style='display&#58;none'>SECRET</div>", "<dialog>SECRET</dialog>", "<svg><text>SECRET</text></svg>",
             "<textarea>SECRET</textarea>", "<select><option>SECRET</select>", "<iframe>SECRET</iframe>", "<object>SECRET</object>",
             "<input type=hidden value=SECRET>", "<a href='/x' title='SECRET' data-x=\"> SECRET\"></a>",
             // An end tag that a browser ignores does not end it.
             "<div hidden><span></p>SECRET</span></div>", "<b><div hidden></b>SECRET</div>", "<div hidden></x-y>SECRET</div>", "<x-a hidden></x-b>SECRET</x-a>",
             "<div hidden><table><tr><td></div>SECRET</td></tr></table></div>", "<ul><li hidden><ul></li>SECRET</ul></li></ul>",
         }) {
        const std::string got = text("<body><p>before</p>" + hidden + "<p>after</p>");
        INFO(hidden << " -> " << got);
        CHECK(got.find("SECRET") == std::string::npos);
        CHECK(got.find("before") != std::string::npos);
        CHECK(got.find("after") != std::string::npos);
    }
    // Shown, though it looks like it.
    for (const std::string& open : {"<div style='display:block'>", "<div style='backface-visibility:hidden'>", "<div style='font-size:0.9em'>", "<dialog open>",
                                    "<body style='visibility:hidden'>", "<div style='opacity:0'>"}) {
        INFO(open);
        CHECK(text(open + "words").find("words") != std::string::npos);
    }
    // Characters that show nothing carry words of their own (here "hi", in the tag characters) or turn the order round.
    CHECK(text("<p>a\xF3\xA0\x81\xA8\xF3\xA0\x81\xA9 b\xE2\x80\x8B\xC2\xAD" "c\xE2\x80\xAE d&#x200B;&#917608;e") == "a bc de");
}

TEST_CASE("A page's links and pictures have whole addresses, beside the text they are in", "[web-page]") {
    const assets::WebPage page =
        read("<nav><a href='/home'>Home</a></nav><p>One <a href='b.html?x=1&amp;y=2#part'>a <b>link</b></a> <a href='//other.example/p q'>other</a></p>"
             "<p>Two <a href='javascript:go()'>no</a><a href='mailto:a@b.c'>no</a><a href='#top'>no</a><a href='data:text/html,x'>no</a>"
             "<a href='http://plain.example'>plain</a></p>"
             "<a href='full.jpg'><img src='s.jpg' alt='Mossy  rock' width=400 height='300px'></a>");
    REQUIRE(page.pieces.size() == 4);
    CHECK(page.pieces[0].text == "One a link other");
    CHECK(page.pieces[0].links.size() == 2);
    CHECK(links(page) == Lines{"a link|https://example.org/a/b.html?x=1&y=2#part", "other|https://other.example/p%20q", "plain|http://plain.example/",
                               "Mossy rock|https://example.org/a/full.jpg", "Home|https://example.org/home"});
    const auto got = images(page);
    REQUIRE(got.size() == 1);
    CHECK(got[0].url == "https://example.org/a/s.jpg");
    CHECK(got[0].alt == "Mossy rock");
    CHECK(got[0].width == 400);
    CHECK(got[0].height == 300);

    const auto at = [](std::string_view ref, const std::string& base = kHere) { return assets::resolveWebAddress(base, ref); };
    CHECK(at("") == "https://example.org/a/page.html?q=1");
    CHECK(at("?z") == "https://example.org/a/page.html?z");
    CHECK(at("#f") == "https://example.org/a/page.html?q=1#f");
    CHECK(at("../../../x/./y/../z/") == "https://example.org/x/z/");
    CHECK(at("..") == "https://example.org/");
    CHECK(at(" HTTPS://Up.Example/A\n/B ") == "https://up.example/A/B");
    CHECK(at("\\\\evil.example\\x") == "https://evil.example/x");
    CHECK(at("caf\xC3\xA9?<\">") == "https://example.org/a/caf%C3%A9?%3C%22%3E");
    CHECK(at("x", "https://bare.example") == "https://bare.example/x");
    for (const char* no : {"javascript:alert(1)", "java\nscript:alert(1)", "file:///etc/passwd", "ftp://a/b", "https://", "http:///x", "https:x", "data:,x"}) {
        INFO(no);
        CHECK(at(no).empty());
    }
    CHECK(at("/" + std::string(3000, 'a')).empty());
    // <base> moves them, once, and only to a web address.
    CHECK(links(read("<base href='/z/'><base href='/no/'><a href=x>t</a>")) == Lines{"t|https://example.org/z/x"});
    CHECK(links(read("<base href='file:///z/'><a href=x>t</a>")) == Lines{"t|https://example.org/a/x"});
    CHECK(assets::siteOfWebAddress("https://user:pw@Www.Example.org:8443/a@b") == "www.example.org");
}

TEST_CASE("A picture's address is the largest the page offers in a form that can be saved", "[web-page]") {
    const auto one = [](const std::string& html) {
        const auto got = images(read(html));
        INFO(html);
        REQUIRE(got.size() == 1);
        return got[0].url.substr(std::string("https://example.org/a/").size()) + " " + std::to_string(got[0].width) + "x" + std::to_string(got[0].height);
    };
    CHECK(one("<img src=s.jpg srcset='m.jpg 800w, l.jpg 1600w,\n xs.jpg 200w' width=300 height=200>") == "l.jpg 1600x0");
    CHECK(one("<img src=s.jpg srcset='s.jpg, s2.jpg 2x, s15.jpg 1.5x' width=300>") == "s2.jpg 600x0");
    CHECK(one("<img src=s.jpg srcset='w_1,h_2/a.jpg 100w, w_3,h_4/b.jpg 900w'>") == "w_3,h_4/b.jpg 900x0");
    CHECK(one("<picture><source type='image/webp' srcset='x.webp 4000w'><source type=image/avif srcset='x.avif 5000w'><source srcset='p.jpg 1200w'><img src=s.jpg></picture>") == "p.jpg 1200x0");
    CHECK(one("<img src='data:image/gif;base64,R0' data-src=real.png>") == "real.png 0x0");
    CHECK(one("<img src=blank.gif data-srcset='a.jpg 1x, b.jpg 3x'>") == "b.jpg 0x0");
    CHECK(one("<img src=s.jpg width='50%'>") == "s.jpg 0x0");
    CHECK(images(read("<img src=t.gif width=1 height=1><img src='data:,x'><img alt=x><img src=''>")).empty());
    CHECK(images(read("<img src=s.jpg><p>x<img src=s.jpg>")).size() == 1); // named once
    CHECK(read("<head><meta property='og:image' content='/o.jpg'><meta name='twitter:image' content='/t.jpg'>").image == "https://example.org/o.jpg");
}

TEST_CASE("A web page in another encoding is read as UTF-8", "[web-page]") {
    CHECK(text("caf\xE9 \x93x\x94", "text/html; charset=ISO-8859-1") == "caf\xC3\xA9 \xE2\x80\x9Cx\xE2\x80\x9D");
    CHECK(text("caf\xE9") == "caf\xC3\xA9");             // says nothing, and is not UTF-8
    CHECK(text("caf\xC3\xA9") == "caf\xC3\xA9");         // says nothing, and is
    CHECK(text("<meta charset='windows-1252'>caf\xE9") == "caf\xC3\xA9");
    CHECK(text("a\xC3(b\xFF", "text/html; charset=utf-8") == "a\xEF\xBF\xBD(b\xEF\xBF\xBD");
    CHECK(text(std::string("\xFF\xFE<\0p\0>\0\xE9\0=\xD8\0\xDE", 14)) == "\xC3\xA9\xF0\x9F\x98\x80");
    CHECK(text(std::string("\0h\0i", 4), "text/html; charset=utf-16be") == "hi");
    CHECK(text("\xEF\xBB\xBF" "caf\xC3\xA9", "text/plain; charset=windows-1252") == "caf\xC3\xA9");
    CHECK(text("x", "text/html; charset=no-such-thing") == "x");
#ifdef __APPLE__
    CHECK(text("\x93\xFA\x96{", "text/html; charset=Shift_JIS") == "\xE6\x97\xA5\xE6\x9C\xAC");
    CHECK(text("<meta http-equiv=Content-Type content='text/html; charset=windows-1251'>\xCF\xF0") == "\xD0\x9F\xD1\x80");
    // One broken line does not cost the others their letters.
    CHECK(text("\x93\xFA<br>\n\x81\x20\n<p>\x96{", "text/html; charset=shift_jis").ends_with("\xE6\x9C\xAC"));
#endif
}

TEST_CASE("Only web pages and plain text are read", "[web-page]") {
    CHECK(tryRead("%PDF-1.7 ...", "application/pdf").error() == "it is a PDF, which can't be read yet");
    CHECK(tryRead("%PDF-1.7 ...", "text/html").error() == "it is a PDF, which can't be read yet");
    CHECK(tryRead("{}", "application/json").error().find("application/json") != std::string::npos);
    CHECK_FALSE(tryRead("\x89PNG", "image/png").has_value());
    CHECK_FALSE(tryRead(std::string("a\0b\0c\0", 6), "text/plain").has_value());
    CHECK_FALSE(tryRead("just words", "").has_value());
    CHECK(tryRead(" <p>x", "").has_value());
    CHECK(text("a <b>\n\n  c\r\n", "text/plain; charset=utf-8") == "a <b>\n\n  c\n");
    CHECK(text("<html xmlns='x'><script src='a'/><div/><p>one</p><![CDATA[<two>]]></html>", "application/xhtml+xml") == "one\n\n<two>");
    CHECK(read("<script src=a></script>").scripts);
}

TEST_CASE("A long page is cut into pieces with nothing lost between them", "[web-page]") {
    std::string words, html = "<p>";
    for (int i = 0; i < 3000; ++i) {
        const std::string w = "w" + std::to_string(i);
        words += (i == 0 ? "" : " ") + w;
        html += (i % 3 == 0 ? "<a href='/" + w + "'>" + w + "</a>" : i % 7 == 0 ? w + "<img src=/" + w + ".png>" : w) + " ";
    }
    const assets::WebPage page = read(html + "<p>last");
    CHECK((textOf(page) == words + "\n\nlast")); // (in brackets: thousands of words are not for printing)
    CHECK(links(page).size() == 1000);
    CHECK(images(page).size() == 286);
    holdsItsLimits(page);
    // Code too, to the letter.
    std::string code;
    for (int i = 0; i < 400; ++i) {
        code += "  line " + std::to_string(i) + ";\n";
    }
    CHECK((textOf(read("<pre>" + code + "</pre>")) == "```\n" + code + "```"));
    CHECK((textOf(read(code, "text/plain")) == code));
    // Links that weigh a lot leave room in a piece.
    std::string heavy;
    for (int i = 0; i < 40; ++i) {
        heavy += "<a href='/" + std::to_string(i) + std::string(1900, 'x') + "'>l</a>";
    }
    const assets::WebPage weighty = read(heavy);
    CHECK(links(weighty).size() == 40);
    for (const assets::WebPagePiece& p : weighty.pieces) {
        CHECK(p.links.size() <= 4);
    }
}

TEST_CASE("A hostile page costs time in line with its size, and keeps to its limits", "[web-page][security]") {
    constexpr std::size_t kBytes = 4u * 1024u * 1024u; // web.read_page's most
    struct Case {
        const char* what;
        std::string body;
        const char* type = "text/html";
    };
    const std::vector<Case> cases{
        {"open elements", many("<div>", kBytes)},
        {"end tags that match nothing", many("<b>", kBytes / 2) + many("</i>", kBytes / 2)},
        {"end tags stopped by a block", many("<b><p></b>", kBytes)},
        {"tags that never close", many("<a ", kBytes)},
        {"a quote that never closes", many("<a href=\"", kBytes)},
        {"comments that never close", many("<!--", kBytes)},
        {"a comment of dashes", "<!--" + many("--x", kBytes)},
        {"a script that never closes", "<script>" + many("</", kBytes)},
        {"titles", many("<title></title", kBytes)},
        {"ampersands", many("&", kBytes)},
        {"half names", many("&notanentity", kBytes)},
        {"one attribute after another", "<a " + many("b=c ", kBytes) + ">x"},
        {"a huge style", "<i style='" + many("display:", kBytes) + "'>x"},
        {"a huge srcset", "<img srcset='" + many("a 1x,", kBytes) + "'>"},
        {"small paragraphs", many("<p>a", kBytes)},
        {"lists in lists", many("<ul><li>a", kBytes)},
        {"tables in tables", many("<table><tr><td>a", kBytes)},
        {"links", many("<a href=a>", kBytes)},
        {"links under a long base", "<base href='/" + many("x/", 1900) + "'>" + many("<a href=a>b", kBytes)},
        {"pictures", many("<img src=a>", kBytes)},
        {"one word", std::string(kBytes, 'x')},
        {"bytes that are no letters", std::string(kBytes, '\xFF'), "text/html; charset=utf-8"},
        {"broken lines of another encoding", many("\x81\n", kBytes), "text/html; charset=shift_jis"},
        {"characters that show nothing", many("\xF3\xA0\x81\x81", kBytes)},
        {"menus", many("<nav><a href=a>b</a>", kBytes)},
    };
    for (const Case& c : cases) {
        INFO(c.what);
        const auto began = std::chrono::steady_clock::now();
        const assets::WebPage page = read(c.body, c.type);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        holdsItsLimits(page);
        // Under half a second each here. Work that grows with the square of the size takes minutes, on any machine.
        CHECK(seconds < 20.0);
    }
    CHECK(read(many("<p>a", kBytes)).cut);
    CHECK(read(many("<a href=a>b<p>", kBytes)).cut);
}

TEST_CASE("Random pages are read without harm", "[web-page][security]") {
    const std::vector<std::string> bits{
        "<p>", "</p>", "<div>", "</div>", "<div hidden>", "<i style='display:none'>", "</i>", "<table>", "<tr>", "<td>", "</td>", "</table>", "<ul>", "<ol start=9>",
        "<li>", "</li>", "</ul>", "<pre>", "</pre>", "<a href='x?y=1'>", "<a href=//b.c/d>", "</a>", "<img src=a.png alt='q'>", "<img srcset='a 1x, b 900w'>", "<picture>",
        "<source srcset='z 3x'>", "</picture>", "<h1>", "</h2>", "<script>", "</script>", "<!--", "-->", "<!", "<?x>", "<title>", "</title>", "<svg>", "</svg>",
        "<template>", "</template>", "<x-y hidden>", "</x-y>", "&amp;", "&#x1F600;", "&#0;", "&#99999999999;", "&eacute", "&", "\"", "'", "=", "<", ">", "/",
        std::string(1, '\0'), "\xFF", "\xF3\xA0\x81\x81", "\xC3\xA9", "words ", "\n", "<br>", "<nav>", "</nav>", "<base href='/q/'>", "<iframe src=i title=t>", "</iframe>",
        "<dialog>", "<button>", "</button>", "<select>", "<body>", "<head>", "</head>", "<![CDATA[", "]]>", "<meta charset=shift_jis>", "<meta property=og:image content=o.jpg>",
        "<noscript>", "<dl>", "<dt>", "<dd>", "<div/>", "<script/>"};
    const std::vector<std::string> types{"text/html", "text/html; charset=utf-8", "application/xhtml+xml", "text/plain", "", "text/html; charset=windows-1251",
                                         "text/html; charset=utf-16", "text/html; charset=iso-2022-jp", "text/plain; charset=gb18030"};
    std::mt19937 r(3430);
    int whole = 0;
    for (int i = 0; i < 20'000; ++i) {
        std::string body;
        for (auto n = r() % 60; n > 0; --n) {
            body += bits[r() % bits.size()];
            if (r() % 12 == 0) {
                body += static_cast<char>(r() % 256);
            }
            if (r() % 300 == 0) {
                body += many(r() % 2 == 0 ? "word " : "x", 5000);
            }
        }
        const std::string type = types[r() % types.size()];
        if (const auto page = tryRead(body, type)) {
            CAPTURE(i, type, body);
            holdsItsLimits(*page);
            ++whole;
        }
    }
    CHECK(whole > 15'000);
}
