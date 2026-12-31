#include "assets/web_page.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <optional>
#include <unordered_set>
#include <utility>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace avgen::assets {

namespace {

constexpr std::size_t kNone = static_cast<std::size_t>(-1);
constexpr std::size_t kTitle = 300;
constexpr std::size_t kLinkText = 160;
constexpr std::size_t kAlt = 300;

char low(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
bool blank(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
bool digit(char c) { return c >= '0' && c <= '9'; }
bool letter(char c) { return low(c) >= 'a' && low(c) <= 'z'; }

std::string lowered(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), low);
    return out;
}

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && blank(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && blank(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

bool sameWord(std::string_view a, std::string_view lower) {
    return a.size() == lower.size() && std::equal(a.begin(), a.end(), lower.begin(), [](char x, char y) { return low(x) == y; });
}

// ---- characters -------------------------------------------------------------------------------------------------------

void put(std::string& out, char32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

constexpr char32_t kBad = 0xFFFD;

// The character at `at`, which moves past it. kBad (and one byte) for what is not UTF-8.
char32_t next(std::string_view s, std::size_t& at) {
    const auto b = [&](std::size_t i) { return static_cast<unsigned char>(s[i]); };
    const unsigned char c = b(at);
    if (c < 0x80) {
        ++at;
        return c;
    }
    const std::size_t n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (n == 0 || at + n > s.size()) {
        ++at;
        return kBad;
    }
    char32_t v = c & (0xFFu >> (n + 1));
    for (std::size_t i = 1; i < n; ++i) {
        if ((b(at + i) & 0xC0) != 0x80) {
            ++at;
            return kBad;
        }
        v = (v << 6) | (b(at + i) & 0x3Fu);
    }
    if ((n == 3 && v < 0x800) || (n == 4 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v < 0xE000)) {
        ++at;
        return kBad;
    }
    at += n;
    return v;
}

bool wholeUtf8(std::string_view s) {
    for (std::size_t at = 0; at < s.size();) {
        const std::size_t from = at;
        if (next(s, at) == kBad && at == from + 1) {
            return false;
        }
    }
    return true;
}

std::string asUtf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t at = 0; at < s.size();) {
        const char32_t c = next(s, at);
        put(out, c == 0 ? kBad : c);
    }
    return out;
}

// Shows nothing where it stands: a way to put words on a page that no person sees (the tag characters above all), or to
// turn the order of the words around.
bool showsNothing(char32_t c) {
    return (c < 0x20 && c != '\n' && c != '\t' && c != '\r' && c != '\f') || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0x61C || c == 0x115F || c == 0x1160 || c == 0x180E || c == 0x200B ||
           c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0x3164 || c == 0xFEFF || c == 0xFFA0 ||
           (c >= 0xFFF0 && c <= 0xFFFB) || (c >= 0xE0000 && c <= 0xE0FFF);
}
bool space(char32_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

constexpr std::array<char16_t, 32> k1252{0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                                         0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                         0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178};

std::string from1252(std::string_view s) {
    std::string out;
    out.reserve(s.size() + s.size() / 8);
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        put(out, c == 0 ? kBad : c >= 0x80 && c < 0xA0 ? char32_t(k1252[c - 0x80]) : char32_t(c));
    }
    return out;
}

std::string from16(std::string_view s, bool big) {
    std::string out;
    out.reserve(s.size());
    const auto unit = [&](std::size_t i) {
        const auto a = static_cast<unsigned char>(s[i]), b = static_cast<unsigned char>(s[i + 1]);
        return static_cast<char32_t>(big ? (a << 8) | b : (b << 8) | a);
    };
    for (std::size_t i = 0; i + 1 < s.size(); i += 2) {
        char32_t c = unit(i);
        if (c >= 0xD800 && c < 0xE000) {
            const char32_t d = c < 0xDC00 && i + 3 < s.size() ? unit(i + 2) : 0;
            if (d >= 0xDC00 && d < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
                i += 2;
            } else {
                c = kBad;
            }
        }
        put(out, c == 0 ? kBad : c);
    }
    return out;
}

#ifdef __APPLE__
// The other encodings, by the system's own tables. Nothing when it does not know the name.
std::optional<std::string> fromNamed(std::string_view s, const std::string& name) {
    CFStringRef label = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(name.data()), static_cast<CFIndex>(name.size()),
                                                kCFStringEncodingASCII, false);
    if (label == nullptr) {
        return std::nullopt;
    }
    const CFStringEncoding encoding = CFStringConvertIANACharSetNameToEncoding(label);
    CFRelease(label);
    if (encoding == kCFStringEncodingInvalidId) {
        return std::nullopt;
    }
    const auto convert = [&](std::string_view part, std::string& out) {
        CFStringRef text = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(part.data()), static_cast<CFIndex>(part.size()),
                                                   encoding, false);
        if (text == nullptr) {
            return false;
        }
        const CFRange all = CFRangeMake(0, CFStringGetLength(text));
        CFIndex size = 0;
        (void)CFStringGetBytes(text, all, kCFStringEncodingUTF8, '?', false, nullptr, 0, &size);
        const std::size_t from = out.size();
        out.resize(from + static_cast<std::size_t>(size));
        (void)CFStringGetBytes(text, all, kCFStringEncodingUTF8, '?', false, reinterpret_cast<UInt8*>(out.data() + from), size, &size);
        out.resize(from + static_cast<std::size_t>(size));
        CFRelease(text);
        return true;
    };
    std::string out;
    if (!convert(s, out)) {
        // Something in it is broken: line by line, so that only that line loses its letters.
        out.clear();
        for (std::size_t at = 0; at < s.size();) {
            const std::size_t end = std::min(s.find('\n', at), s.size() - 1) + 1;
            const std::string_view line = s.substr(at, end - at);
            if (!convert(line, out)) {
                for (const char c : line) {
                    put(out, static_cast<unsigned char>(c) < 0x80 ? static_cast<char32_t>(c) : kBad);
                }
            }
            at = end;
        }
    }
    return asUtf8(out);
}
#else
std::optional<std::string> fromNamed(std::string_view, const std::string&) { return std::nullopt; }
#endif

// The value of `charset=` in a type or in the page's first lines; "" when there is none.
std::string charsetIn(std::string_view text) {
    const std::string s = lowered(text);
    for (std::size_t at = s.find("charset"); at != std::string::npos; at = s.find("charset", at + 7)) {
        std::size_t i = at + 7;
        while (i < s.size() && blank(s[i])) {
            ++i;
        }
        if (i >= s.size() || s[i] != '=') {
            continue;
        }
        ++i;
        while (i < s.size() && (blank(s[i]) || s[i] == '"' || s[i] == '\'')) {
            ++i;
        }
        std::size_t end = i;
        while (end < s.size() && (std::isalnum(static_cast<unsigned char>(s[end])) != 0 || s[end] == '-' || s[end] == '_' || s[end] == ':' || s[end] == '.')) {
            ++end;
        }
        return s.substr(i, std::min<std::size_t>(end - i, 40));
    }
    return {};
}

std::string decoded(std::string_view s, std::string_view contentType, bool plain) {
    if (s.starts_with("\xEF\xBB\xBF")) {
        return asUtf8(s.substr(3));
    }
    if (s.starts_with("\xFF\xFE") || s.starts_with("\xFE\xFF")) {
        return from16(s.substr(2), s[0] == '\xFE');
    }
    std::string name = charsetIn(contentType);
    if (name == "utf-16" || name == "utf-16le" || name == "utf-16be") {
        return from16(s, name == "utf-16be");
    }
    if (name.empty() && !plain) {
        name = charsetIn(s.substr(0, 2048));
        if (name.starts_with("utf-16")) {
            name = "utf-8"; // it was read as single bytes to get here
        }
    }
    // The commonest wrong label is a page of UTF-8 that says something else, or nothing.
    if (name.empty() || name == "utf-8" || name == "utf8") {
        return !name.empty() || wholeUtf8(s) ? asUtf8(s) : from1252(s);
    }
    if (name == "iso-8859-1" || name == "latin1" || name == "windows-1252" || name == "cp1252" || name == "us-ascii" || name == "ascii") {
        return from1252(s);
    }
    if (auto other = fromNamed(s, name)) {
        return std::move(*other);
    }
    return wholeUtf8(s) ? asUtf8(s) : from1252(s);
}

// ---- entities ---------------------------------------------------------------------------------------------------------

struct Named {
    const char* name;
    std::uint16_t c;
};
constexpr Named kNamed[] = {
#include "assets/html_entities.inc"
};

// The character an `&...` at `at` (on the &) stands for, moving past it; nothing when it is only an ampersand.
std::optional<char32_t> entity(std::string_view s, std::size_t& at, bool inAttribute) {
    std::size_t i = at + 1;
    if (i < s.size() && s[i] == '#') {
        ++i;
        const bool hex = i < s.size() && low(s[i]) == 'x';
        i += hex ? 1 : 0;
        char32_t v = 0;
        const std::size_t from = i;
        for (; i < s.size() && (digit(s[i]) || (hex && std::isxdigit(static_cast<unsigned char>(s[i])) != 0)); ++i) {
            v = std::min<char32_t>(v * (hex ? 16 : 10) + static_cast<char32_t>(digit(s[i]) ? s[i] - '0' : low(s[i]) - 'a' + 10), 0x110000);
        }
        if (i == from) {
            return std::nullopt;
        }
        at = i < s.size() && s[i] == ';' ? i + 1 : i;
        if (v >= 0x80 && v < 0xA0) {
            return k1252[v - 0x80];
        }
        return v == 0 || v > 0x10FFFF || (v >= 0xD800 && v < 0xE000) ? kBad : v;
    }
    std::size_t end = i;
    while (end < s.size() && end - i < 12 && std::isalnum(static_cast<unsigned char>(s[end])) != 0) {
        ++end;
    }
    const bool closed = end < s.size() && s[end] == ';';
    std::string_view name = s.substr(i, end - i);
    if (!closed) {
        // The few that old pages leave open. Not in an attribute: "?a=1&copy=2".
        constexpr std::array<std::string_view, 7> kLeftOpen{"amp", "lt", "gt", "quot", "nbsp", "copy", "reg"};
        const auto* const old = std::ranges::find_if(kLeftOpen, [&](std::string_view o) { return name.starts_with(o); });
        if (inAttribute || old == kLeftOpen.end()) {
            return std::nullopt;
        }
        name = *old;
        end = i + name.size();
    }
    const auto* const found = std::lower_bound(std::begin(kNamed), std::end(kNamed), name, [](const Named& a, std::string_view b) { return a.name < b; });
    if (found == std::end(kNamed) || name != found->name) {
        return std::nullopt;
    }
    at = closed ? end + 1 : end;
    return found->c;
}

std::string attributeText(std::string_view s) {
    std::string out;
    for (std::size_t at = 0; at < s.size();) {
        if (s[at] == '&') {
            if (const auto c = entity(s, at, true)) {
                put(out, *c);
                continue;
            }
        }
        out += s[at++];
    }
    return out;
}

// One line of words: blanks run together, what shows nothing left out, at most `most` bytes.
std::string line(std::string_view s, std::size_t most) {
    std::string out;
    bool gap = false;
    for (std::size_t at = 0; at < s.size();) {
        const char32_t c = next(s, at);
        if (showsNothing(c)) {
            continue;
        }
        if (space(c)) {
            gap = !out.empty();
            continue;
        }
        if (out.size() + 5 > most) {
            out += "...";
            break;
        }
        if (gap) {
            out += ' ';
            gap = false;
        }
        put(out, c);
    }
    return out;
}

// ---- addresses --------------------------------------------------------------------------------------------------------

struct Address {
    std::string scheme, host, path, query; // the query with its '?'
};

std::optional<Address> split(std::string_view url) {
    const std::size_t colon = url.find("://");
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    Address a;
    a.scheme = lowered(url.substr(0, colon));
    url.remove_prefix(colon + 3);
    url = url.substr(0, url.find('#'));
    const std::size_t end = std::min(url.find_first_of("/?"), url.size());
    a.host = lowered(url.substr(0, end));
    url.remove_prefix(end);
    const std::size_t q = std::min(url.find('?'), url.size());
    a.path = url.substr(0, q);
    a.query = url.substr(q);
    if (a.host.empty() || (a.scheme != "http" && a.scheme != "https")) {
        return std::nullopt;
    }
    return a;
}

std::string withoutDots(std::string_view path) {
    std::vector<std::string_view> parts;
    bool folder = false;
    for (std::size_t at = path.starts_with('/') ? 1 : 0; at <= path.size();) {
        const std::size_t end = std::min(path.find('/', at), path.size());
        const std::string_view part = path.substr(at, end - at);
        folder = part == "." || part == "..";
        if (part == "..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
        } else if (part != ".") {
            parts.push_back(part);
        }
        at = end + 1;
    }
    std::string out;
    for (const std::string_view p : parts) {
        out += '/';
        out += p;
    }
    return folder || out.empty() ? out + "/" : out;
}

std::string resolved(const Address& base, std::string_view given) {
    given = trimmed(given);
    if (given.size() > kWebAddress) {
        return {};
    }
    std::string ref;
    for (const char c : given) {
        if (c != '\t' && c != '\n' && c != '\r') {
            ref += c;
        }
    }
    // Before the query a backslash is a slash, as browsers have it.
    for (std::size_t i = 0; i < ref.size() && ref[i] != '?' && ref[i] != '#'; ++i) {
        ref[i] = ref[i] == '\\' ? '/' : ref[i];
    }
    std::string fragment;
    if (const std::size_t hash = ref.find('#'); hash != std::string::npos) {
        fragment = ref.substr(hash);
        ref.resize(hash);
    }
    Address a = base;
    std::size_t colon = 0;
    while (colon < ref.size() && (letter(ref[colon]) || (colon > 0 && (digit(ref[colon]) || ref[colon] == '+' || ref[colon] == '-' || ref[colon] == '.')))) {
        ++colon;
    }
    if (colon > 0 && colon < ref.size() && ref[colon] == ':') {
        const auto whole = split(ref);
        if (!whole) {
            return {}; // mailto:, javascript:, data:, ...
        }
        a = *whole;
    } else if (ref.starts_with("//")) {
        const auto whole = split(base.scheme + ":" + ref);
        if (!whole) {
            return {};
        }
        a = *whole;
    } else if (!ref.empty()) {
        const std::size_t q = std::min(ref.find('?'), ref.size());
        const std::string path = ref.substr(0, q);
        if (path.starts_with('/')) {
            a.path = path;
        } else if (!path.empty()) {
            const std::size_t last = a.path.rfind('/');
            a.path = (last == std::string::npos ? "/" : a.path.substr(0, last + 1)) + path;
        }
        a.query = ref.substr(q);
    }
    std::string out = a.scheme + "://" + a.host;
    constexpr std::string_view kHex = "0123456789ABCDEF";
    for (const std::string& part : {withoutDots(a.path), a.query, fragment}) {
        for (const char ch : part) {
            const auto c = static_cast<unsigned char>(ch);
            if (c <= 0x20 || c >= 0x7F || std::strchr("\"<>\\^`{|}", ch) != nullptr) {
                out += '%';
                out += kHex[c >> 4];
                out += kHex[c & 15];
            } else {
                out += ch;
            }
        }
        if (out.size() > kWebAddress) {
            return {};
        }
    }
    // The host stays as it is written. A character that shows nothing, or a blank, has no place in one.
    for (std::size_t at = 0; at < a.host.size();) {
        const char32_t c = next(a.host, at);
        if (c <= 0x20 || c == kBad || space(c) || showsNothing(c)) {
            return {};
        }
    }
    return out;
}

// ---- elements ---------------------------------------------------------------------------------------------------------

enum : std::uint16_t {
    Block = 1,    // starts and ends a line
    Void = 2,     // has no end tag
    Raw = 4,      // what is in it is not markup
    Hides = 8,    // nothing in it is for reading
    Special = 16, // an end tag of an inline element does not reach through it
    Wall = 32,    // nor does any other's but a table's
};
enum Name : std::uint8_t { Unknown, A, Address_, Applet, Area, Article, Aside, Audio, Base, Blockquote, Body, Br, Button, Canvas, Caption, Center, Col, Datalist, Dd,
                           Details, Dialog, Dir, Div, Dl, Dt, Embed, Fieldset, Figcaption, Figure, Footer, Form, Frame, Frameset, H1, H2, H3, H4, H5, H6, Head,
                           Header, Hgroup, Hr, Html, Iframe, Img, Input, Legend, Li, Link, Main, Marquee, Math, Menu, Meta, Nav, Noembed, Noframes, Noscript, Object,
                           Ol, Optgroup, Option, P, Param, Picture, Pre, Script, Search, Section, Select, Source, Style, Summary, Svg, Table, Tbody, Td, Template,
                           Textarea, Tfoot, Th, Thead, Title, Tr, Track, Ul, Video, Wbr, Xmp, kNames };
struct Element {
    std::string_view name;
    std::uint16_t is;
};
constexpr std::uint16_t kBox = Block | Special;
// In the order of `Name`, which is the alphabet's.
constexpr std::array<Element, kNames> kElements{{
    {"", 0}, {"a", 0}, {"address", kBox}, {"applet", Special | Wall | Hides}, {"area", Void}, {"article", kBox}, {"aside", kBox},
    {"audio", Hides}, {"base", Void}, {"blockquote", kBox}, {"body", kBox}, {"br", Void}, {"button", Special}, {"canvas", Hides},
    {"caption", kBox | Wall}, {"center", kBox}, {"col", Void}, {"datalist", Hides}, {"dd", kBox}, {"details", kBox},
    {"dialog", kBox}, {"dir", kBox}, {"div", kBox}, {"dl", kBox}, {"dt", kBox}, {"embed", Void}, {"fieldset", kBox},
    {"figcaption", kBox}, {"figure", kBox}, {"footer", kBox}, {"form", kBox}, {"frame", Void}, {"frameset", Special}, {"h1", kBox},
    {"h2", kBox}, {"h3", kBox}, {"h4", kBox}, {"h5", kBox}, {"h6", kBox}, {"head", Special}, {"header", kBox}, {"hgroup", kBox},
    {"hr", Block | Void}, {"html", Special | Wall}, {"iframe", Raw}, {"img", Void}, {"input", Void}, {"legend", kBox}, {"li", kBox},
    {"link", Void}, {"main", kBox}, {"marquee", Special | Wall}, {"math", 0}, {"menu", kBox}, {"meta", Void}, {"nav", kBox},
    {"noembed", Raw}, {"noframes", Raw}, {"noscript", Special | Hides}, {"object", Special | Wall | Hides}, {"ol", kBox},
    {"optgroup", 0}, {"option", 0}, {"p", kBox}, {"param", Void}, {"picture", 0}, {"pre", kBox}, {"script", Raw}, {"search", kBox},
    {"section", kBox}, {"select", Special | Hides}, {"source", Void}, {"style", Raw}, {"summary", kBox}, {"svg", Hides},
    {"table", kBox | Wall}, {"tbody", kBox}, {"td", Special | Wall}, {"template", Special | Wall | Hides}, {"textarea", Raw},
    {"tfoot", kBox}, {"th", Special | Wall}, {"thead", kBox}, {"title", Raw}, {"tr", kBox}, {"track", Void}, {"ul", kBox},
    {"video", Hides}, {"wbr", Void}, {"xmp", Raw},
}};
constexpr bool inOrder() {
    for (std::size_t i = 1; i < kElements.size(); ++i) {
        if (!(kElements[i - 1].name < kElements[i].name)) {
            return false;
        }
    }
    return true;
}
static_assert(inOrder());

Name nameOf(std::string_view s) {
    if (s.size() > 10) {
        return Unknown;
    }
    const std::string n = lowered(s);
    const auto* const at = std::lower_bound(kElements.begin() + 1, kElements.end(), std::string_view(n), [](const Element& e, std::string_view b) { return e.name < b; });
    return at != kElements.end() && at->name == n ? static_cast<Name>(at - kElements.begin()) : Unknown;
}

// The attributes that are looked at, as slices of the page. The first of a name counts.
enum Attribute : std::uint8_t { Alt, Charset, Content, DataLazySrc, DataOriginal, DataSrc, DataSrcset, Height, Hidden, Href, NameA, OpenA, Property, Src, Srcset, Start, StyleA, TitleA, Type, Width, kAttributes };
constexpr std::array<std::string_view, kAttributes> kAttributeNames{"alt", "charset", "content", "data-lazy-src", "data-original", "data-src", "data-srcset",
                                                                    "height", "hidden", "href", "name", "open", "property", "src", "srcset", "start", "style",
                                                                    "title", "type", "width"};
struct Tag {
    Name name = Unknown;
    std::string_view written;
    bool end = false;
    bool closesItself = false;
    std::array<std::string_view, kAttributes> value{};
    std::array<bool, kAttributes> has{};
};

// Whether an inline style hides the element. Escapes and what a style sheet says are not looked at. Nor is opacity:0: many
// pages begin so and fade in.
bool styleHides(std::string_view style) {
    std::string s = ";";
    for (const char c : style.substr(0, 4096)) {
        if (!blank(c)) {
            s += low(c);
        }
    }
    s += ';';
    for (const std::string_view hides : {";display:none", ";visibility:hidden", ";visibility:collapse", ";font-size:0"}) {
        for (std::size_t at = s.find(hides); at != std::string::npos; at = s.find(hides, at + 1)) {
            std::size_t i = at + hides.size();
            if (hides.back() == '0') { // 0, 0.0, 0px, 0%; not 0.5
                while (i < s.size() && (s[i] == '.' || s[i] == '0')) {
                    ++i;
                }
                while (i < s.size() && (letter(s[i]) || s[i] == '%')) {
                    ++i;
                }
            }
            if (s[i] == ';' || s[i] == '!') {
                return true;
            }
        }
    }
    return false;
}

int size(std::string_view s) {
    s = trimmed(s);
    int v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    const std::string_view rest(end, static_cast<std::size_t>(s.data() + s.size() - end));
    return ec == std::errc{} && v > 0 && v <= 100'000 && (rest.empty() || rest == "px" || rest.starts_with('.')) ? v : 0;
}

struct Choice {
    std::string_view url;
    double weight = 0.0; // how many pixels wide, or how many to a point
    bool wide = false;   // it is a width
};

// The largest of a srcset. An address can hold commas, so it ends at a blank.
void largest(std::string_view s, Choice& best) {
    s = s.substr(0, 64 * 1024);
    std::size_t at = 0;
    for (int n = 0; n < 200; ++n) {
        while (at < s.size() && (blank(s[at]) || s[at] == ',')) {
            ++at;
        }
        const std::size_t from = at;
        while (at < s.size() && !blank(s[at])) {
            ++at;
        }
        std::string_view url = s.substr(from, at - from);
        if (url.empty()) {
            return;
        }
        Choice c{url, 1.0, false};
        if (url.back() == ',') {
            while (!c.url.empty() && c.url.back() == ',') {
                c.url.remove_suffix(1);
            }
        } else {
            const std::size_t end = std::min(s.find(',', at), s.size());
            const std::string_view d = trimmed(s.substr(at, end - at));
            at = end;
            std::size_t i = 0;
            double v = 0.0, part = 0.0;
            for (; i < d.size() && i < 12 && (digit(d[i]) || d[i] == '.'); ++i) {
                if (d[i] == '.') {
                    part = 1.0;
                } else {
                    part /= 10.0;
                    v = part > 0.0 ? v + part * (d[i] - '0') : v * 10.0 + (d[i] - '0');
                }
            }
            if (i > 0 && i < d.size() && (d[i] == 'w' || d[i] == 'x')) {
                c.weight = v;
                c.wide = d[i] == 'w';
            }
        }
        if (!c.url.empty() && !c.url.starts_with("data:") &&
            (best.url.empty() || (c.wide == best.wide ? c.weight > best.weight : c.wide))) {
            best = c;
        }
    }
}

bool keptElsewhere(std::string_view type) { // forms reference.fetch_image cannot save
    const std::string t = lowered(trimmed(type));
    return t == "image/webp" || t == "image/avif" || t == "image/jxl" || t.starts_with("image/svg");
}

// ---- the reader -------------------------------------------------------------------------------------------------------

class Reader {
public:
    Reader(std::string_view page, const Address& base, bool strict) : s_(page), base_(base), strict_(strict) {}

    WebPage html() {
        while (at_ < s_.size() && !stop_) {
            const std::size_t open = std::min(s_.find('<', at_), s_.size());
            words(s_.substr(at_, open - at_), true);
            at_ = open;
            if (at_ < s_.size()) {
                markup();
            }
        }
        return finish();
    }

    WebPage plain() {
        code_ = fenced_ = true; // as it stands
        words(s_, false);
        return finish();
    }

private:
    struct Open {
        std::uint64_t written = 0; // which unknown one
        std::size_t special = kNone, wall = kNone, p = kNone; // the nearest of each at or above it
        Name name = Unknown;
    };

    std::string_view s_;
    std::size_t at_ = 0;
    Address base_;
    bool strict_; // XHTML: `<x/>` is closed
    bool based_ = false;
    WebPage page_;
    std::vector<WebPagePiece> last_; // a menu's links
    std::unordered_set<std::string> pictures_;
    std::size_t tried_ = 0; // addresses worked out
    bool stop_ = false;
    std::size_t beside_ = 0; // characters of links and pictures in `now_`, and in the last of `last_`
    std::size_t menu_ = 0;
    std::size_t links_ = 0;
    std::size_t images_ = 0;

    std::vector<Open> open_;
    std::array<std::vector<std::size_t>, kNames> where_; // each name's places in `open_`
    std::size_t hidden_ = kNone; // the outermost open element that is not shown

    WebPagePiece now_;
    std::string gap_;         // what will stand before `now_`
    bool soft_ = false;       // a blank is due before the next word
    std::string lead_;        // "- ", "## ", "```\n": put before the first word
    bool row_ = false;        // `now_` is a list item or a table's row
    bool lastRow_ = false;
    bool code_ = false;       // in <pre>: blanks and lines stay
    bool fenced_ = false;
    std::size_t cell_ = 0;    // where the table cell's text begins in `now_.text`
    std::vector<int> lists_;  // each open list's next number; -1 for bullets

    bool inLink_ = false;
    std::string linkUrl_;
    std::string linkText_;
    Choice source_; // the best <source> of the open <picture>

    [[nodiscard]] std::size_t innermost(Name n) const { return where_[n].empty() ? kNone : where_[n].back(); }
    [[nodiscard]] bool inside(Name n) const { return !where_[n].empty(); }
    // `a` is nearer than `b`; one that is not there is farther than all.
    static bool nearer(std::size_t a, std::size_t b) { return a != kNone && (b == kNone || a > b); }

    // ---- pieces

    void flush(std::string gap) {
        while (!code_ && !now_.text.empty() && (now_.text.back() == ' ' || now_.text.back() == '\n')) {
            now_.text.pop_back();
        }
        if (!now_.text.empty() || !now_.links.empty() || !now_.images.empty()) {
            if (now_.text.empty()) {
                now_.before.clear();
            } else {
                now_.before = page_.pieces.empty() ? "" : gap_;
                gap_ = std::move(gap);
                lastRow_ = row_;
            }
            page_.pieces.push_back(std::move(now_));
            now_ = {};
            beside_ = 0;
            stop_ = page_.pieces.size() >= kWebPagePieces;
            page_.cut = page_.cut || stop_;
        }
        cell_ = 0;
    }

    // A line ends. In a small table cell it is only a blank; a large cell is a page laid out with a table.
    void lineEnds(bool hard) {
        if (code_) {
            if (!now_.text.empty() && now_.text.back() != '\n') {
                now_.text += '\n';
            }
            return;
        }
        const std::size_t cell = std::max(where_[Td].empty() ? 0 : where_[Td].back() + 1, where_[Th].empty() ? 0 : where_[Th].back() + 1);
        if (!hard && cell > (where_[Table].empty() ? 0 : where_[Table].back() + 1) && now_.text.size() - std::min(cell_, now_.text.size()) < 300) {
            soft_ = true;
            return;
        }
        flush({});
        gap_ = "\n\n";
        soft_ = false;
        row_ = row_ && !lead_.empty(); // "- " still waits for its words
    }

    void character(char32_t c) {
        if (code_) {
            if (now_.text.empty() && !fenced_ && c == '\n') {
                return;
            }
            lead();
            put(now_.text, c);
            if ((c == '\n' && now_.text.size() >= kWebPiece) || now_.text.size() >= kWebPiece + 200) {
                flush("");
            }
            return;
        }
        if (space(c)) {
            soft_ = true;
            return;
        }
        if (now_.text.empty()) {
            if (row_ && lastRow_ && gap_ == "\n\n") {
                gap_ = "\n";
            }
            if (soft_ && gap_.empty()) {
                gap_ = " "; // the piece before was full, and a blank came after
            }
        } else if (soft_) {
            if (now_.text.size() >= kWebPiece) {
                flush(" ");
            } else if (now_.text.back() != ' ' && now_.text.back() != '\n') {
                now_.text += ' ';
            }
        }
        soft_ = false;
        lead();
        put(now_.text, c);
        if (now_.text.size() >= kWebPiece + 200) {
            flush("");
        }
    }
    void lead() {
        if (!lead_.empty()) {
            now_.text += std::exchange(lead_, {});
            fenced_ = code_;
        }
    }

    void words(std::string_view s, bool markup) {
        if (hidden_ != kNone || s.empty()) {
            return;
        }
        const bool menu = inside(Nav);
        for (std::size_t at = 0; at < s.size() && !stop_;) {
            std::optional<char32_t> c;
            if (markup && s[at] == '&') {
                c = entity(s, at, false);
            }
            if (!c) {
                c = next(s, at);
                if (*c == '\r') {
                    continue;
                }
            }
            if (showsNothing(*c)) {
                continue;
            }
            if (inLink_ && linkText_.size() < kLinkText * 2) {
                put(linkText_, *c);
            }
            if (!menu) {
                character(*c);
            }
        }
    }

    // ---- links and pictures

    std::string address(std::string_view attribute) {
        attribute = trimmed(attribute);
        if (attribute.empty() || attribute.front() == '#' || attribute.size() > 4 * kWebAddress) {
            return {};
        }
        if (++tried_ > 4 * kWebPageLinks) {
            page_.cut = true;
            return {};
        }
        return resolved(base_, attributeText(attribute));
    }

    void link(std::string url, std::string text) {
        if (url.empty()) {
            return;
        }
        if (links_ >= kWebPageLinks) {
            page_.cut = true;
            return;
        }
        ++links_;
        WebPageLink l{std::move(text), std::move(url)};
        if (inside(Nav)) {
            if (last_.empty() || last_.back().links.size() >= kWebPieceLinks || menu_ >= kWebPieceAddresses) {
                last_.emplace_back();
                menu_ = 0;
            }
            menu_ += l.url.size() + l.text.size();
            last_.back().links.push_back(std::move(l));
            return;
        }
        if (now_.links.size() >= kWebPieceLinks || beside_ >= kWebPieceAddresses) {
            makeRoom();
        }
        const bool there = std::ranges::any_of(now_.links, [&](const WebPageLink& o) { return o.url == l.url && (o.text == l.text || l.text.empty()); });
        if (!there) {
            beside_ += l.url.size() + l.text.size();
            now_.links.push_back(std::move(l));
        }
    }
    // The piece is full of links or pictures: what follows goes in another, which carries on where this one stops.
    void makeRoom() {
        const bool row = row_;
        const bool soft = soft_;
        flush(soft ? " " : "");
        soft_ = soft;
        row_ = row;
    }
    void linkEnds() {
        if (inLink_) {
            inLink_ = false;
            link(std::move(linkUrl_), line(linkText_, kLinkText));
            linkText_.clear();
            linkUrl_.clear();
        }
    }

    void picture(const Tag& t) {
        Choice best = std::exchange(source_, {});
        const auto lazy = [&](Attribute a) {
            if (best.url.empty() && t.has[a] && !trimmed(t.value[a]).empty()) {
                best = Choice{trimmed(t.value[a]), 1.0, false};
            }
        };
        largest(t.value[DataSrcset], best);
        largest(t.value[Srcset], best);
        // `src` is often a stand-in until a script puts the real one there.
        lazy(DataSrc);
        lazy(DataOriginal);
        lazy(DataLazySrc);
        const std::string_view src = trimmed(t.value[Src]);
        const bool fromSrc = best.url.empty() || (!best.wide && best.weight <= 1.0 && !src.empty() && !t.has[DataSrc] && !t.has[DataOriginal] && !t.has[DataLazySrc]);
        if (fromSrc) {
            best = Choice{src, 1.0, false};
        }
        WebPageImage image;
        image.alt = line(attributeText(t.value[Alt]), kAlt);
        if (inLink_ && !image.alt.empty() && linkText_.size() < kLinkText * 2) {
            linkText_ += " " + image.alt + " ";
        }
        const int w = size(t.value[Width]), h = size(t.value[Height]);
        if ((w > 0 && w <= 2) || (h > 0 && h <= 2) || best.url.empty()) {
            return; // a counter, not a picture
        }
        if (images_ >= kWebPageImages) {
            page_.cut = true;
            return;
        }
        image.url = address(best.url);
        if (best.wide) {
            image.width = static_cast<int>(std::min(best.weight, 100'000.0));
        } else {
            // The page says how large it shows the picture; one for a sharper screen has that many times more.
            const double times = std::clamp(best.weight, 1.0, 10.0);
            image.width = static_cast<int>(w * times);
            image.height = static_cast<int>(h * times);
        }
        if (image.url.empty() || !pictures_.insert(image.url).second) {
            return;
        }
        ++images_;
        if (now_.images.size() >= kWebPieceImages || beside_ >= kWebPieceAddresses) {
            makeRoom();
        }
        beside_ += image.url.size() + image.alt.size();
        now_.images.push_back(std::move(image));
    }

    // ---- open elements

    void closed(const Open& e) {
        switch (e.name) {
        case Pre:
            if (!inside(Pre)) {
                if (fenced_) {
                    if (now_.text.empty() || now_.text.back() != '\n') {
                        now_.text += '\n';
                    }
                    now_.text += "```";
                }
                code_ = fenced_ = false;
                lead_.clear();
            }
            break;
        case Ul:
        case Ol:
        case Menu:
        case Dir:
            if (!lists_.empty()) {
                lists_.pop_back();
            }
            break;
        case A: linkEnds(); break;
        case Picture: source_ = {}; break;
        default: break;
        }
    }
    // Closes everything down to `to`, and it too.
    void closeTo(std::size_t to) {
        while (open_.size() > to) {
            const Open e = open_.back();
            const std::uint16_t is = kElements[e.name].is;
            if ((is & Block) != 0 && hidden_ == kNone) {
                if (e.name == Pre) {
                    where_[e.name].pop_back();
                    closed(e);
                    where_[e.name].push_back(open_.size() - 1);
                }
                lineEnds(e.name == Tr || e.name == Table || e.name == Li || (e.name >= H1 && e.name <= H6));
                if (e.name == Li || (e.name >= H1 && e.name <= H6)) {
                    lead_.clear();
                }
            }
            open_.pop_back();
            where_[e.name].pop_back();
            if (e.name != Pre || hidden_ != kNone) {
                closed(e);
            }
            if (hidden_ == open_.size()) {
                hidden_ = kNone;
            }
        }
    }

    void push(const Tag& t, bool hides) {
        Open e;
        e.name = t.name;
        if (!open_.empty()) {
            e.special = open_.back().special;
            e.wall = open_.back().wall;
            e.p = open_.back().p;
        }
        const std::size_t here = open_.size();
        const std::uint16_t is = kElements[t.name].is;
        if (t.name == Unknown) {
            e.written = hashOf(t.written);
        }
        e.special = (is & Special) != 0 ? here : e.special;
        if ((is & Wall) != 0) {
            e.wall = here;
            e.p = kNone;
        }
        if (t.name == Button) {
            e.p = kNone;
        }
        if (t.name == P) {
            e.p = here;
        }
        open_.push_back(e);
        where_[t.name].push_back(here);
        if (hides && hidden_ == kNone) {
            hidden_ = here;
        }
    }
    static std::uint64_t hashOf(std::string_view s) {
        std::uint64_t h = 1469598103934665603ull;
        for (const char c : s.substr(0, 200)) {
            h = (h ^ static_cast<unsigned char>(low(c))) * 1099511628211ull;
        }
        return h;
    }

    void endTag(const Tag& t) {
        if (t.name == Br) {
            lineEnds(false);
            return;
        }
        if (open_.empty()) {
            return;
        }
        const Open& top = open_.back();
        std::size_t to = innermost(t.name);
        const std::uint16_t is = kElements[t.name].is;
        if (t.name >= H1 && t.name <= H6) { // any heading's end ends the heading
            for (int n = H1; n <= H6; ++n) {
                to = nearer(innermost(static_cast<Name>(n)), to) ? innermost(static_cast<Name>(n)) : to;
            }
        }
        if (to == kNone || t.name == Body || t.name == Html) {
            return; // what comes after them still belongs to the page
        }
        if (t.name == Li && (nearer(innermost(Ul), to) || nearer(innermost(Ol), to))) {
            return;
        }
        if (t.name == P) {
            to = top.p;
        } else if (t.name == Unknown && open_[to].written != hashOf(t.written)) {
            return;
        } else if ((is & Special) == 0) {
            if (nearer(top.special, to)) {
                return;
            }
        } else if (t.name == Table || t.name == Td || t.name == Th || t.name == Tr || t.name == Tbody || t.name == Thead || t.name == Tfoot) {
            if (nearer(innermost(Template), to) || (t.name != Table && nearer(innermost(Table), to))) {
                return;
            }
        } else if (nearer(top.wall, to)) {
            return;
        }
        if (to != kNone) {
            closeTo(to);
        }
    }

    void startTag(const Tag& t) {
        const std::uint16_t is = kElements[t.name].is;
        // What the start of this one ends.
        if (!open_.empty()) {
            if (inside(Svg) && (is & Block) != 0) {
                closeTo(innermost(Svg));
            }
            if ((is & Block) != 0 && t.name != Body && t.name != Tr && t.name != Tbody && !open_.empty() && open_.back().p != kNone) {
                closeTo(open_.back().p);
            }
            const auto ends = [&](Name open, std::initializer_list<Name> within) {
                const std::size_t to = innermost(open);
                if (to != kNone && std::ranges::none_of(within, [&](Name w) { return nearer(innermost(w), to); })) {
                    closeTo(to);
                }
            };
            switch (t.name) {
            case Li: ends(Li, {Ul, Ol, Menu, Dir, Table, Template}); break;
            case Dt:
            case Dd:
                ends(Dt, {Dl, Table, Template});
                ends(Dd, {Dl, Table, Template});
                break;
            case Td:
            case Th:
                ends(Td, {Table, Template});
                ends(Th, {Table, Template});
                break;
            case Tr:
                ends(Tr, {Table, Template});
                break;
            case Tbody:
            case Thead:
            case Tfoot:
                ends(Tbody, {Table, Template});
                ends(Thead, {Table, Template});
                ends(Tfoot, {Table, Template});
                break;
            case A:
                if (const std::size_t to = innermost(A); to != kNone && !nearer(open_.back().special, to)) {
                    closeTo(to);
                }
                linkEnds();
                break;
            case Body:
            case Head:
                if (t.name == Body && inside(Head)) {
                    closeTo(innermost(Head));
                }
                break;
            default: break;
            }
        }
        const bool shown = hidden_ == kNone;
        // (A page that hides its whole body shows it when its scripts have run.)
        const bool hides = t.name != Body && t.name != Html && ((is & Hides) != 0 || t.has[Hidden] || (t.has[StyleA] && styleHides(attributeText(t.value[StyleA].substr(0, 8192)))) ||
                           (t.name == Dialog && !t.has[OpenA]));
        if (shown && !hides && (is & Block) != 0) {
            lineEnds(t.name == Tr || t.name == Table || t.name == Pre || t.name == Ul || t.name == Ol || t.name == Li || (t.name >= H1 && t.name <= H6));
        }
        if (shown && !hides) {
            shownStart(t);
        }
        if ((is & Raw) != 0) {
            raw(t, shown && !hides);
            return;
        }
        const bool closesItself = t.closesItself && (strict_ || t.name == Svg || t.name == Math || inside(Svg));
        if ((is & Void) != 0 || closesItself) {
            return;
        }
        push(t, hides);
        if (t.name == Ul || t.name == Ol || t.name == Menu || t.name == Dir) {
            lists_.push_back(t.name == Ol ? std::max(size(t.value[Start]), 1) : -1);
        }
        if (t.name == Pre && shown && !hides) {
            code_ = true;
        }
    }

    // What an element that is shown means for the text.
    void shownStart(const Tag& t) {
        switch (t.name) {
        case Br: lineBreak(); break;
        case A:
            linkUrl_ = address(t.value[Href]);
            linkText_.clear();
            inLink_ = !linkUrl_.empty();
            break;
        case Area:
        case Iframe:
        case Frame: {
            const std::string name = line(attributeText(t.value[t.name == Area ? Alt : TitleA]), kLinkText);
            link(address(t.value[t.name == Area ? Href : Src]),
                 t.name == Area ? name : name.empty() ? "a page shown inside this one" : name + " (shown inside this page)");
            break;
        }
        case Img: picture(t); break;
        case Source:
            if (inside(Picture) && !keptElsewhere(t.value[Type])) {
                largest(t.value[Srcset], source_);
                largest(t.value[DataSrcset], source_);
            }
            break;
        case Li: {
            const std::size_t deep = std::min<std::size_t>(lists_.empty() ? 0 : lists_.size() - 1, 6);
            lead_ = std::string(deep * 2, ' ');
            lead_ += lists_.empty() || lists_.back() < 0 ? "- " : std::to_string(lists_.back()) + ". ";
            if (!lists_.empty() && lists_.back() >= 0) {
                ++lists_.back();
            }
            row_ = true;
            break;
        }
        case H1:
        case H2:
        case H3:
        case H4:
        case H5:
        case H6: lead_ = std::string(static_cast<std::size_t>(t.name - H1) + 1, '#') + " "; break;
        case Pre: lead_ = code_ ? "" : "```\n"; break;
        case Tr:
        case Dt:
        case Dd: row_ = true; break;
        case Td:
        case Th:
            if (!now_.text.empty()) {
                now_.text += now_.text.back() == ' ' ? "| " : " | ";
                soft_ = false;
            }
            cell_ = now_.text.size();
            row_ = true;
            break;
        case Base:
            if (!based_ && t.has[Href]) {
                based_ = true;
                if (const auto b = split(address(t.value[Href]))) {
                    base_ = *b;
                }
            }
            break;
        case Meta: meta(t); break;
        default: break;
        }
    }

    void lineBreak() {
        if (code_) {
            character('\n');
        } else if (!now_.text.empty() && now_.text.size() < kWebPiece && !row_ && !now_.text.ends_with("\n\n")) {
            while (now_.text.back() == ' ') {
                now_.text.pop_back();
            }
            now_.text += '\n';
            soft_ = false;
        } else {
            soft_ = true;
        }
    }

    void meta(const Tag& t) {
        const std::string name = lowered(trimmed(t.has[Property] ? t.value[Property] : t.value[NameA]).substr(0, 40));
        if (page_.image.empty() && (name == "og:image" || name == "og:image:url" || name == "og:image:secure_url" || name == "twitter:image")) {
            page_.image = address(t.value[Content]);
        }
    }

    // Up to its own end tag, or the end of the page.
    void raw(const Tag& t, bool shown) {
        const std::string_view name = kElements[t.name].name;
        page_.scripts = page_.scripts || t.name == Script;
        if (strict_ && t.closesItself) {
            return;
        }
        const std::size_t from = at_;
        std::size_t end = s_.size();
        at_ = s_.size();
        for (std::size_t i = s_.find("</", from); i != std::string_view::npos; i = s_.find("</", i + 2)) {
            const std::size_t after = i + 2 + name.size();
            if (after <= s_.size() && sameWord(s_.substr(i + 2, name.size()), name) &&
                (after == s_.size() || blank(s_[after]) || s_[after] == '>' || s_[after] == '/')) {
                end = i;
                at_ = std::min(s_.find('>', after), s_.size() - 1) + 1;
                break;
            }
        }
        const std::string_view text = s_.substr(from, end - from);
        if (t.name == Title && shown && page_.title.empty() && !inside(Svg)) {
            page_.title = line(attributeText(text.substr(0, std::min<std::size_t>(text.size(), 4 * kTitle))), kTitle);
        } else if (t.name == Xmp && shown) {
            words(text, false);
        }
    }

    // ---- markup, from a '<'

    void markup() {
        const char c = at_ + 1 < s_.size() ? s_[at_ + 1] : '\0';
        if (c == '!') {
            if (s_.substr(at_, 4) == "<!--") {
                std::size_t i = at_ + 4;
                if (s_.substr(i, 1) == ">" || s_.substr(i, 2) == "->") {
                    at_ = s_.find('>', i) + 1;
                    return;
                }
                for (i = s_.find("--", i); i != std::string_view::npos; i = s_.find("--", i + 1)) {
                    const std::string_view end = s_.substr(i + 2, 2);
                    if (end.starts_with('>') || end == "!>") {
                        at_ = i + (end.front() == '>' ? 3 : 4);
                        return;
                    }
                }
                at_ = s_.size();
                return;
            }
            if (strict_ && s_.substr(at_, 9) == "<![CDATA[") {
                const std::size_t end = std::min(s_.find("]]>", at_ + 9), s_.size());
                words(s_.substr(at_ + 9, end - at_ - 9), false);
                at_ = std::min(end + 3, s_.size());
                return;
            }
        }
        if (c == '!' || c == '?' || (c == '/' && (at_ + 2 >= s_.size() || !letter(s_[at_ + 2])))) {
            at_ = std::min(s_.find('>', at_), s_.size() - 1) + 1;
            return;
        }
        if (c != '/' && !letter(c)) {
            words("<", false); // "a < b"
            ++at_;
            return;
        }
        Tag t;
        t.end = c == '/';
        at_ += t.end ? 2 : 1;
        const std::size_t name = at_;
        while (at_ < s_.size() && !blank(s_[at_]) && s_[at_] != '>' && s_[at_] != '/') {
            ++at_;
        }
        t.written = s_.substr(name, at_ - name);
        t.name = nameOf(t.written);
        if (!attributes(t)) {
            at_ = s_.size(); // the page ends inside the tag: there is no such tag
            return;
        }
        if (t.end) {
            endTag(t);
        } else {
            startTag(t);
        }
    }

    // To the '>'. False when there is none.
    bool attributes(Tag& t) {
        while (at_ < s_.size()) {
            const char c = s_[at_];
            if (c == '>') {
                ++at_;
                return true;
            }
            if (blank(c) || c == '/') {
                t.closesItself = c == '/' && at_ + 1 < s_.size() && s_[at_ + 1] == '>';
                ++at_;
                continue;
            }
            const std::size_t from = at_;
            ++at_; // a '=' here begins a name
            while (at_ < s_.size() && !blank(s_[at_]) && s_[at_] != '=' && s_[at_] != '>' && s_[at_] != '/') {
                ++at_;
            }
            const std::string_view name = s_.substr(from, at_ - from);
            while (at_ < s_.size() && blank(s_[at_])) {
                ++at_;
            }
            std::string_view value;
            if (at_ < s_.size() && s_[at_] == '=') {
                ++at_;
                while (at_ < s_.size() && blank(s_[at_])) {
                    ++at_;
                }
                if (at_ < s_.size() && (s_[at_] == '"' || s_[at_] == '\'')) {
                    const std::size_t end = s_.find(s_[at_], at_ + 1);
                    if (end == std::string_view::npos) {
                        return false;
                    }
                    value = s_.substr(at_ + 1, end - at_ - 1);
                    at_ = end + 1;
                } else {
                    const std::size_t begin = at_;
                    while (at_ < s_.size() && !blank(s_[at_]) && s_[at_] != '>') {
                        ++at_;
                    }
                    value = s_.substr(begin, at_ - begin);
                }
            }
            if (name.size() <= 13) {
                for (std::size_t i = 0; i < kAttributes; ++i) {
                    if (!t.has[i] && sameWord(name, kAttributeNames[i])) {
                        t.has[i] = true;
                        t.value[i] = value;
                    }
                }
            }
        }
        return false;
    }

    WebPage finish() {
        closeTo(0);
        linkEnds();
        flush("");
        for (WebPagePiece& p : last_) {
            page_.pieces.push_back(std::move(p));
        }
        return std::move(page_);
    }
};

} // namespace

std::string resolveWebAddress(const std::string& base, std::string_view reference) {
    const auto b = split(base);
    return b ? resolved(*b, reference) : std::string{};
}

std::string siteOfWebAddress(std::string_view url) {
    const auto a = split(url);
    if (!a) {
        return {};
    }
    std::string host = a->host.substr(a->host.rfind('@') + 1);
    if (const std::size_t colon = host.rfind(':'); colon != std::string::npos && host.find(']') == std::string::npos) {
        host.resize(colon);
    }
    return line(host, 100);
}

std::expected<WebPage, std::string> readWebPage(std::span<const std::uint8_t> bytes, std::string_view contentType, const std::string& url) {
    const std::string_view body(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const std::string type = lowered(trimmed(contentType.substr(0, contentType.find(';'))));
    if (type == "application/pdf" || body.starts_with("%PDF-")) {
        return std::unexpected("it is a PDF, which can't be read yet");
    }
    const bool xhtml = type == "application/xhtml+xml";
    const bool plain = type == "text/plain";
    if (!xhtml && !plain && type != "text/html" && !type.empty()) {
        return std::unexpected("it is not a web page or plain text (the site says " + line(type, 80) + ")");
    }
    const bool wide = body.starts_with("\xFF\xFE") || body.starts_with("\xFE\xFF") || charsetIn(contentType).starts_with("utf-16");
    const std::string_view first = body.substr(0, 4096);
    if (!wide && static_cast<std::size_t>(std::count(first.begin(), first.end(), '\0')) > first.size() / 50) {
        return std::unexpected("it says it is text, and its bytes are not");
    }
    if (type.empty() && !trimmed(body.starts_with("\xEF\xBB\xBF") ? body.substr(3) : body).starts_with('<')) {
        return std::unexpected("the site does not say what it is, and it does not look like a web page");
    }
    const auto base = split(url);
    if (!base) {
        return std::unexpected("its address can't be read");
    }
    const std::string text = decoded(body, contentType, plain);
    Reader reader(text, *base, xhtml);
    return plain ? reader.plain() : reader.html();
}

} // namespace avgen::assets
