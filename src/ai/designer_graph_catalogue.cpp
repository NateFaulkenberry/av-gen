#include "ai/designer_graph.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

// ---- the XML ----------------------------------------------------------------------------------------------------------

const SbsXml* SbsXml::child(std::string_view n) const {
    for (const auto& k : kids) {
        if (k->name == n) {
            return k.get();
        }
    }
    return nullptr;
}
SbsXml* SbsXml::child(std::string_view n) {
    return const_cast<SbsXml*>(std::as_const(*this).child(n));
}
std::vector<const SbsXml*> SbsXml::children(std::string_view n) const {
    std::vector<const SbsXml*> out;
    for (const auto& k : kids) {
        if (k->name == n) {
            out.push_back(k.get());
        }
    }
    return out;
}
std::vector<SbsXml*> SbsXml::children(std::string_view n) {
    std::vector<SbsXml*> out;
    for (auto& k : kids) {
        if (k->name == n) {
            out.push_back(k.get());
        }
    }
    return out;
}
std::string SbsXml::attr(std::string_view n) const {
    for (const auto& [k, val] : attrs) {
        if (k == n) {
            return val;
        }
    }
    return {};
}
std::string SbsXml::childV(std::string_view n) const {
    const SbsXml* c = child(n);
    return c != nullptr ? c->v() : std::string{};
}
SbsXml& SbsXml::add(std::string_view n) {
    kids.push_back(std::make_unique<SbsXml>());
    kids.back()->name = std::string(n);
    return *kids.back();
}
SbsXml& SbsXml::addV(std::string_view n, std::string_view value) {
    SbsXml& c = add(n);
    c.attrs.emplace_back("v", std::string(value));
    return c;
}
void SbsXml::setV(std::string_view n, std::string_view value) {
    SbsXml* c = child(n);
    if (c == nullptr) {
        addV(n, value);
        return;
    }
    for (auto& [k, val] : c->attrs) {
        if (k == "v") {
            val = std::string(value);
            return;
        }
    }
    c->attrs.emplace_back("v", std::string(value));
}
void SbsXml::eraseKid(const SbsXml* kid) {
    kids.erase(std::remove_if(kids.begin(), kids.end(), [&](const auto& k) { return k.get() == kid; }), kids.end());
}

namespace {

constexpr int kMaxDepth = 256;

bool nameStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == ':'; }
bool nameChar(char c) { return nameStart(c) || std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '.'; }

void appendUtf8(std::string& out, unsigned long cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

class XmlReader {
public:
    explicit XmlReader(std::string_view s) : s_(s) {}

    Result<std::unique_ptr<SbsXml>> run() {
        if (s_.substr(0, 3) == "\xEF\xBB\xBF") {
            i_ = 3;
        }
        std::unique_ptr<SbsXml> root;
        while (true) {
            skipSpace();
            if (i_ >= s_.size()) {
                break;
            }
            if (!startsWith("<")) {
                return err("text outside the root element");
            }
            if (startsWith("<?")) {
                if (!skipUntil("?>")) {
                    return err("an unterminated <? ?> declaration");
                }
            } else if (startsWith("<!--")) {
                if (!skipUntil("-->")) {
                    return err("an unterminated comment");
                }
            } else if (startsWith("<!")) {
                return err("a DOCTYPE or entity declaration (not allowed)");
            } else {
                if (root != nullptr) {
                    return err("a second root element");
                }
                auto e = element(0);
                if (!e) {
                    return std::unexpected(e.error());
                }
                root = std::move(*e);
            }
        }
        if (root == nullptr) {
            return err("no root element");
        }
        return root;
    }

private:
    std::unexpected<Error> err(const std::string& what) const {
        int line = 1;
        int col = 1;
        for (std::size_t k = 0; k < i_ && k < s_.size(); ++k) {
            if (s_[k] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        return fail("not well-formed XML: {} (line {}, column {})", what, line, col);
    }
    bool startsWith(std::string_view t) const { return s_.substr(i_, t.size()) == t; }
    void skipSpace() {
        while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) {
            ++i_;
        }
    }
    bool skipUntil(std::string_view t) {
        const std::size_t at = s_.find(t, i_);
        if (at == std::string_view::npos) {
            return false;
        }
        i_ = at + t.size();
        return true;
    }
    Result<std::string> name() {
        if (i_ >= s_.size() || !nameStart(s_[i_])) {
            return err("a name was expected");
        }
        const std::size_t b = i_;
        while (i_ < s_.size() && nameChar(s_[i_])) {
            ++i_;
        }
        return std::string(s_.substr(b, i_ - b));
    }
    // Decodes `&...;` at s_[i_] into out.
    bool entity(std::string& out) {
        const std::size_t semi = s_.find(';', i_);
        if (semi == std::string_view::npos || semi - i_ > 12) {
            return false;
        }
        const std::string_view body = s_.substr(i_ + 1, semi - i_ - 1);
        if (body == "lt") {
            out += '<';
        } else if (body == "gt") {
            out += '>';
        } else if (body == "amp") {
            out += '&';
        } else if (body == "quot") {
            out += '"';
        } else if (body == "apos") {
            out += '\'';
        } else if (body.size() > 1 && body[0] == '#') {
            const bool hex = body[1] == 'x' || body[1] == 'X';
            const std::string digits(body.substr(hex ? 2 : 1));
            if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [&](char c) {
                    return hex ? std::isxdigit(static_cast<unsigned char>(c)) != 0 : std::isdigit(static_cast<unsigned char>(c)) != 0;
                })) {
                return false;
            }
            const unsigned long cp = std::strtoul(digits.c_str(), nullptr, hex ? 16 : 10);
            if (cp == 0 || cp > 0x10FFFF) {
                return false;
            }
            appendUtf8(out, cp);
        } else {
            return false;
        }
        i_ = semi + 1;
        return true;
    }
    Result<std::unique_ptr<SbsXml>> element(int depth) {
        if (depth > kMaxDepth) {
            return err("elements nested too deeply");
        }
        ++i_; // '<'
        auto n = name();
        if (!n) {
            return std::unexpected(n.error());
        }
        auto e = std::make_unique<SbsXml>();
        e->name = *n;
        while (true) {
            skipSpace();
            if (i_ >= s_.size()) {
                return err("the file ends inside a tag");
            }
            if (s_[i_] == '/') {
                if (!startsWith("/>")) {
                    return err("'/' must be followed by '>'");
                }
                i_ += 2;
                return e;
            }
            if (s_[i_] == '>') {
                ++i_;
                break;
            }
            auto an = name();
            if (!an) {
                return std::unexpected(an.error());
            }
            skipSpace();
            if (i_ >= s_.size() || s_[i_] != '=') {
                return err("an attribute needs '='");
            }
            ++i_;
            skipSpace();
            if (i_ >= s_.size() || (s_[i_] != '"' && s_[i_] != '\'')) {
                return err("an attribute value needs quotes");
            }
            const char q = s_[i_++];
            std::string val;
            while (true) {
                if (i_ >= s_.size()) {
                    return err("an attribute value is not closed");
                }
                const char c = s_[i_];
                if (c == q) {
                    ++i_;
                    break;
                }
                if (c == '<') {
                    return err("'<' inside an attribute value");
                }
                if (c == '&') {
                    if (!entity(val)) {
                        return err("an unknown entity");
                    }
                    continue;
                }
                val += c;
                ++i_;
            }
            for (const auto& [k, unused] : e->attrs) {
                if (k == *an) {
                    return err("attribute '" + *an + "' given twice");
                }
            }
            e->attrs.emplace_back(*an, std::move(val));
        }
        // content
        std::string text;
        while (true) {
            if (i_ >= s_.size()) {
                return err("the file ends inside <" + e->name + ">");
            }
            if (s_[i_] != '<') {
                if (s_[i_] == '&') {
                    if (!entity(text)) {
                        return err("an unknown entity");
                    }
                } else {
                    text += s_[i_++];
                }
                continue;
            }
            if (startsWith("</")) {
                i_ += 2;
                auto cn = name();
                if (!cn) {
                    return std::unexpected(cn.error());
                }
                if (*cn != e->name) {
                    return err("</" + *cn + "> closes <" + e->name + ">");
                }
                skipSpace();
                if (i_ >= s_.size() || s_[i_] != '>') {
                    return err("a closing tag needs '>'");
                }
                ++i_;
                break;
            }
            if (startsWith("<!--")) {
                if (!skipUntil("-->")) {
                    return err("an unterminated comment");
                }
                continue;
            }
            if (startsWith("<![CDATA[")) {
                const std::size_t end = s_.find("]]>", i_);
                if (end == std::string_view::npos) {
                    return err("an unterminated CDATA section");
                }
                text.append(s_.substr(i_ + 9, end - i_ - 9));
                i_ = end + 3;
                continue;
            }
            if (startsWith("<!") || startsWith("<?")) {
                return err("a declaration inside an element");
            }
            auto k = element(depth + 1);
            if (!k) {
                return std::unexpected(k.error());
            }
            e->kids.push_back(std::move(*k));
        }
        if (e->kids.empty()) {
            const auto b = text.find_first_not_of(" \t\r\n");
            if (b != std::string::npos) {
                e->text = text.substr(b, text.find_last_not_of(" \t\r\n") - b + 1);
            }
        }
        return e;
    }

    std::string_view s_;
    std::size_t i_ = 0;
};

void escapeInto(std::string& out, const std::string& s, bool attribute) {
    for (const char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"':
            if (attribute) {
                out += "&quot;";
            } else {
                out += c;
            }
            break;
        case '\n':
            out += attribute ? "&#10;" : "\n";
            break;
        case '\r':
            out += attribute ? "&#13;" : "\r";
            break;
        case '\t':
            out += attribute ? "&#9;" : "\t";
            break;
        default: out += c;
        }
    }
}

// Down to a node (package > content > graph > compNodes > compNode) each element has its own line and indent; inside a node
// the element is written on one line, as Designer writes it, so a node, an input or an output is one line of the file.
constexpr int kLineDepth = 4;

void writeElement(std::string& out, const SbsXml& e, int depth) {
    const bool line = depth <= kLineDepth;        // starts its own line
    const bool kidsOnLines = depth < kLineDepth;  // its children each start theirs
    if (line) {
        out.append(static_cast<std::size_t>(depth), ' ');
    }
    out += '<';
    out += e.name;
    for (const auto& [k, v] : e.attrs) {
        out += ' ';
        out += k;
        out += "=\"";
        escapeInto(out, v, true);
        out += '"';
    }
    if (e.kids.empty() && e.text.empty()) {
        out += line ? "/>\n" : "/>";
        return;
    }
    out += '>';
    if (e.kids.empty()) {
        escapeInto(out, e.text, false);
    } else {
        if (kidsOnLines) {
            out += '\n';
        }
        for (const auto& k : e.kids) {
            writeElement(out, *k, depth + 1);
        }
        if (kidsOnLines) {
            out.append(static_cast<std::size_t>(depth), ' ');
        }
    }
    out += "</";
    out += e.name;
    out += line ? ">\n" : ">";
}

} // namespace

Result<std::unique_ptr<SbsXml>> parseSbsXml(std::string_view text) { return XmlReader(text).run(); }

std::string writeSbsXml(const SbsXml& root) {
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    writeElement(out, root, 0);
    return out;
}

// ---- values -----------------------------------------------------------------------------------------------------------

json SbsSetting::toJson(bool full) const {
    json j{{"id", id}, {"type", type}};
    if (!def.empty()) {
        j["default"] = def;
    }
    if (!min.empty()) {
        j["min"] = min;
    }
    if (!max.empty()) {
        j["max"] = max;
    }
    if (!group.empty()) {
        j["group"] = group;
    }
    if (!values.empty()) {
        json vs = json::array();
        for (const SbsEnumValue& v : values) {
            vs.push_back(fmt::format("{} = {}", v.value, v.name));
        }
        j["values"] = vs;
    }
    if (full) {
        if (!label.empty() && label != id) {
            j["label"] = label;
        }
        if (!description.empty()) {
            j["description"] = description;
        }
    }
    return j;
}

const SbsSetting* SbsNodeDef::setting(std::string_view id) const {
    for (const SbsSetting& s : settings) {
        if (s.id == id) {
            return &s;
        }
    }
    return nullptr;
}
const SbsPort* SbsNodeDef::input(std::string_view id) const {
    for (const SbsPort& p : inputs) {
        if (p.id == id) {
            return &p;
        }
    }
    return nullptr;
}
const SbsPort* SbsNodeDef::output(std::string_view id) const {
    for (const SbsPort& p : outputs) {
        if (p.id == id) {
            return &p;
        }
    }
    return nullptr;
}

namespace {
std::string shorten(const std::string& s, std::size_t n) {
    if (s.size() <= n) {
        return s;
    }
    std::size_t cut = n;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return s.substr(0, cut) + "...";
}
} // namespace

json SbsNodeDef::toJson(bool full) const {
    json j{{"name", name}, {"kind", atomic ? "atomic" : "library"}};
    if (!package.empty()) {
        j["package"] = package;
    }
    if (!label.empty() && label != name) {
        j["label"] = label;
    }
    if (!category.empty()) {
        j["category"] = category;
    }
    if (!description.empty()) {
        j["description"] = full ? description : shorten(description, 110);
    }
    if (!note.empty()) {
        j["note"] = note;
    }
    const auto ports = [&](const std::vector<SbsPort>& ps) {
        json a = json::array();
        for (const SbsPort& p : ps) {
            if (!full) {
                a.push_back(p.id);
                continue;
            }
            json pj{{"id", p.id}};
            if (!p.label.empty() && p.label != p.id) {
                pj["label"] = p.label;
            }
            if (!p.usage.empty()) {
                pj["usage"] = p.usage;
            }
            if (!p.description.empty()) {
                pj["description"] = p.description;
            }
            a.push_back(std::move(pj));
        }
        return a;
    };
    j["inputs"] = ports(inputs);
    j["outputs"] = ports(outputs);
    if (full) {
        json ss = json::array();
        for (const SbsSetting& s : settings) {
            ss.push_back(s.toJson(true));
        }
        j["settings"] = ss;
    } else {
        j["settings"] = static_cast<int>(settings.size());
    }
    return j;
}

namespace {

std::string trimWs(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) {
        return {};
    }
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

// Designer's own text carries a little HTML: <b>, <i>, entities.
std::string plain(std::string s) {
    std::string out;
    bool tag = false;
    for (const char c : s) {
        if (c == '<') {
            tag = true;
        } else if (c == '>' && tag) {
            tag = false;
        } else if (!tag) {
            out += c;
        }
    }
    for (const auto& [from, to] : {std::pair<const char*, const char*>{"&lt;", "<"}, {"&gt;", ">"}, {"&amp;", "&"}, {"&quot;", "\""}}) {
        for (std::size_t at = out.find(from); at != std::string::npos; at = out.find(from, at + 1)) {
            out.replace(at, std::strlen(from), to);
        }
    }
    return trimWs(out);
}

std::string typeNameFor(int code) {
    switch (code) {
    case 256: return "FLOAT1";
    case 512: return "FLOAT2";
    case 1024: return "FLOAT3";
    case 2048: return "FLOAT4";
    case 16: return "INTEGER1";
    case 32: return "INTEGER2";
    case 64: return "INTEGER3";
    case 128: return "INTEGER4";
    case 4: return "BOOLEAN";
    case 16384: return "STRING";
    default: return {};
    }
}

} // namespace

SbsNodeDef sbsGraphInterface(const SbsXml& graph) {
    SbsNodeDef d;
    d.name = graph.childV("identifier");
    d.label = d.name;
    if (const SbsXml* at = graph.child("attributes")) {
        if (const std::string l = at->childV("label"); !l.empty()) {
            d.label = l;
        }
        d.category = at->childV("category");
        d.description = at->childV("description");
    }
    if (const SbsXml* pis = graph.child("paraminputs")) {
        for (const SbsXml* pi : pis->children("paraminput")) {
            const int code = std::atoi(pi->childV("type").c_str());
            const std::string id = pi->childV("identifier");
            std::string label = id;
            if (const SbsXml* at = pi->child("attributes"); at != nullptr && !at->childV("label").empty()) {
                label = at->childV("label");
            }
            if (code == 1 || code == 2) { // an image input: colour or grayscale
                SbsPort p;
                p.id = id;
                p.label = label;
                p.usage = code == 1 ? "color" : "grayscale";
                if (const SbsXml* at = pi->child("attributes")) {
                    p.description = plain(at->childV("description"));
                }
                d.inputs.push_back(std::move(p));
                continue;
            }
            SbsSetting s;
            s.id = id;
            s.label = label;
            s.type = typeNameFor(code);
            if (s.type.empty()) {
                s.type = fmt::format("TYPE{}", code);
            }
            if (const SbsXml* dv = pi->child("defaultValue"); dv != nullptr && !dv->kids.empty()) {
                s.def = dv->kids[0]->v();
            }
            s.group = pi->childV("group");
            s.connectable = pi->childV("isConnectable") == "1";
            if (const SbsXml* at = pi->child("attributes")) {
                s.description = plain(at->childV("description"));
            }
            if (const SbsXml* w = pi->child("defaultWidget")) {
                if (const SbsXml* os = w->child("options")) {
                    for (const SbsXml* o : os->children("option")) {
                        const std::string n = o->childV("name");
                        const std::string v = trimWs(o->childV("value"));
                        if (n == "min") {
                            s.min = v;
                        } else if (n == "max") {
                            s.max = v;
                        }
                    }
                }
            }
            d.settings.push_back(std::move(s));
        }
    }
    if (const SbsXml* os = graph.child("graphOutputs")) {
        for (const SbsXml* o : os->children("graphoutput")) {
            SbsPort p;
            p.id = o->childV("identifier");
            p.label = p.id;
            if (const SbsXml* at = o->child("attributes"); at != nullptr && !at->childV("label").empty()) {
                p.label = at->childV("label");
            }
            if (const SbsXml* us = o->child("usages")) {
                for (const SbsXml* u : us->children("usage")) {
                    p.usage = u->childV("name");
                    break;
                }
            }
            d.outputs.push_back(std::move(p));
        }
    }
    return d;
}

// ---- the atomic nodes: Designer's Python API reference ----------------------------------------------------------------

namespace {

// `SDValueFloat2(float2(1,1))` -> {FLOAT2, "1 1"}; `SDValueEnum("sbs::x",3)` -> {INTEGER1, "3", enum "sbs::x"}.
struct ParsedValue {
    std::string type;
    std::string def;
    std::string enumName;
};
std::optional<ParsedValue> parseValueSpec(const std::string& spec) {
    static const std::regex re{R"(^SDValue(\w+)\((.*)\)$)"};
    std::smatch m;
    if (!std::regex_match(spec, m, re)) {
        return std::nullopt;
    }
    const std::string kind = m[1];
    const std::string args = m[2];
    ParsedValue p;
    if (kind == "Enum") {
        static const std::regex en{R"re("([^"]+)"\s*,\s*(-?\d+))re"};
        std::smatch e;
        if (std::regex_search(args, e, en)) {
            p.enumName = e[1];
            p.def = e[2];
        }
        p.type = "INTEGER1";
        return p;
    }
    static const std::map<std::string, std::string> types{
        {"Float", "FLOAT1"}, {"Float2", "FLOAT2"}, {"Float3", "FLOAT3"}, {"Float4", "FLOAT4"}, {"Int", "INTEGER1"},
        {"Int2", "INTEGER2"}, {"Int3", "INTEGER3"}, {"Int4", "INTEGER4"}, {"Bool", "BOOLEAN"}, {"String", "STRING"}};
    const auto t = types.find(kind);
    if (t == types.end()) {
        return std::nullopt;
    }
    p.type = t->second;
    // the numbers inside the innermost parentheses
    const std::size_t open = args.find('(');
    const std::size_t close = args.rfind(')');
    std::string body = open != std::string::npos && close != std::string::npos && close > open ? args.substr(open + 1, close - open - 1) : args;
    if (kind == "String") {
        body.erase(std::remove(body.begin(), body.end(), '"'), body.end());
    }
    for (char& c : body) {
        if (c == ',') {
            c = ' ';
        }
    }
    if (kind == "Bool") {
        body = body.find("true") != std::string::npos || body == "1" ? "1" : "0";
    }
    p.def = trimWs(body);
    return p;
}

std::string quoted(const std::string& line, const std::string& key) {
    const std::string start = key + ": '";
    const std::size_t at = line.find(start);
    if (at == std::string::npos) {
        return {};
    }
    const std::size_t b = at + start.size();
    const std::size_t e = line.rfind('\'');
    return e != std::string::npos && e >= b ? line.substr(b, e - b) : std::string{};
}

// The nodes the editor does not add: they need a function graph, a resource or a structure the tool does not write.
const char* needsXml(const std::string& name) {
    static const std::map<std::string, const char*> notes{
        {"bitmap", "needs an image resource: write it with designer.cook"},
        {"fxmaps", "an FX-map has its own pattern graph: write it with designer.cook"},
        {"pixelprocessor", "runs a function graph per pixel: write it with designer.cook"},
        {"valueprocessor", "runs a function graph on values: write it with designer.cook"},
        {"svg", "needs an SVG resource: write it with designer.cook"},
    };
    const auto it = notes.find(name);
    return it == notes.end() ? "" : it->second;
}

std::vector<SbsNodeDef> parseAtomic(const std::string& text) {
    std::vector<SbsNodeDef> defs;
    std::map<std::string, std::vector<SbsEnumValue>> enums;
    std::istringstream in(text);
    std::string line;
    enum class Part { None, Node, Enum } part = Part::None;
    SbsNodeDef cur;
    std::string enumName;
    bool inOutput = false;
    SbsSetting* lastSetting = nullptr;
    SbsPort* lastPort = nullptr;
    std::vector<std::pair<std::pair<std::size_t, std::size_t>, std::string>> enumRefs; // (def index, setting index) -> enum
    const auto flush = [&] {
        if (part == Part::Node && !cur.name.empty()) {
            defs.push_back(std::move(cur));
        }
        cur = SbsNodeDef{};
        lastSetting = nullptr;
        lastPort = nullptr;
        inOutput = false;
    };
    static const std::regex head{R"(^\[\d+/\d+\] 'sbs::compositing::(\w+)'$)"};
    static const std::regex prop{R"(^      \* '([^']+)'(?: = (.*?))?(?: \[(.*)\])?$)"};
    while (std::getline(in, line)) {
        std::smatch m;
        if (std::regex_match(line, m, head)) {
            flush();
            const std::string n = m[1];
            part = Part::Node;
            cur.name = n;
            cur.atomic = true;
            enumName.clear();
            continue;
        }
        if (line.rfind("   * 'sbs::compositing::", 0) == 0 && line.find("(SDTypeEnum)") != std::string::npos) {
            // The heading above this line looked like a node's: it was an enumeration's.
            cur = SbsNodeDef{};
            lastSetting = nullptr;
            lastPort = nullptr;
            inOutput = false;
            part = Part::Enum;
            const std::size_t b = line.find("'sbs::compositing::") + 19;
            enumName = line.substr(b, line.find('\'', b) - b);
            enums[enumName];
            continue;
        }
        if (part == Part::Enum) {
            static const std::regex ev{R"(^      \* int (\w+) = SDValueInt\(int\((-?\d+)\)\)$)"};
            if (std::regex_match(line, m, ev)) {
                enums[enumName].push_back(SbsEnumValue{std::atoi(m[2].str().c_str()), m[1]});
            } else if (line.rfind("         * Label: '", 0) == 0 && !enums[enumName].empty()) {
                const std::string l = plain(quoted(line, "Label"));
                if (!l.empty()) {
                    enums[enumName].back().name = l;
                }
            }
            continue;
        }
        if (part != Part::Node) {
            continue;
        }
        if (line.rfind("   * Label: '", 0) == 0) {
            cur.label = plain(quoted(line, "Label"));
        } else if (line.rfind("   * Description: '", 0) == 0) {
            cur.description = plain(quoted(line, "Description"));
        } else if (line.rfind("   * SDPropertyCategory = 'Output'", 0) == 0) {
            inOutput = true;
            lastSetting = nullptr;
            lastPort = nullptr;
        } else if (line.rfind("   * SDPropertyCategory", 0) == 0) {
            inOutput = false;
        } else if (std::regex_match(line, m, prop)) {
            std::string id = m[1];
            const std::string spec = m[2];
            const std::string flags = m[3];
            lastSetting = nullptr;
            lastPort = nullptr;
            if (spec.empty() && flags.find("CONNECTABLE") != std::string::npos) {
                SbsPort p;
                p.id = id;
                if (inOutput) {
                    p.id = "output";
                    p.label = "Output";
                    cur.outputs.push_back(std::move(p));
                    lastPort = &cur.outputs.back();
                } else {
                    cur.inputs.push_back(std::move(p));
                    lastPort = &cur.inputs.back();
                }
                continue;
            }
            if (spec.empty()) {
                continue;
            }
            const auto pv = parseValueSpec(spec);
            if (!pv) {
                continue;
            }
            if (!id.empty() && id[0] == '$') {
                id.erase(0, 1);
            }
            SbsSetting s;
            s.id = id;
            s.type = pv->type;
            s.def = pv->def;
            cur.settings.push_back(std::move(s));
            lastSetting = &cur.settings.back();
            if (!pv->enumName.empty()) {
                static const std::string prefix = "sbs::compositing::";
                enumRefs.push_back({{defs.size(), cur.settings.size() - 1},
                                    pv->enumName.rfind(prefix, 0) == 0 ? pv->enumName.substr(prefix.size()) : pv->enumName});
            }
        } else if (line.rfind("         * Label: '", 0) == 0) {
            const std::string l = plain(quoted(line, "Label"));
            if (lastSetting != nullptr) {
                lastSetting->label = l;
            } else if (lastPort != nullptr) {
                lastPort->label = l;
            }
        } else if (line.rfind("         * Description: '", 0) == 0) {
            const std::string d = plain(quoted(line, "Description"));
            if (lastSetting != nullptr) {
                lastSetting->description = shorten(d, 240);
            } else if (lastPort != nullptr) {
                lastPort->description = d;
            }
        }
    }
    // a node still open at the end of its section is flushed by the next head or the end
    flush();
    // The enum of a setting that sat in the node being read when `defs` was not yet pushed: indexes were taken before the push,
    // which is the node's own position.
    for (const auto& [at, enumKey] : enumRefs) {
        if (at.first < defs.size() && at.second < defs[at.first].settings.size()) {
            const auto e = enums.find(enumKey);
            if (e != enums.end()) {
                defs[at.first].settings[at.second].values = e->second;
            }
        }
    }
    // Only the nodes a graph holds as filters; the input/output bridges are not filters.
    defs.erase(std::remove_if(defs.begin(), defs.end(),
                              [](const SbsNodeDef& d) {
                                  return d.name == "input_color" || d.name == "input_grayscale" || d.name == "input_value" ||
                                         d.name == "output";
                              }),
               defs.end());
    for (SbsNodeDef& d : defs) {
        d.note = needsXml(d.name);
    }
    return defs;
}

} // namespace

// ---- the catalogue ----------------------------------------------------------------------------------------------------

namespace {
// The type of a node's value as a package sets it: its constant, or what a plain read of a setting returns.
std::string learnedType(const SbsXml& v) {
    static const std::map<std::string, std::string> tags{
        {"constantValueFloat1", "FLOAT1"}, {"constantValueFloat2", "FLOAT2"}, {"constantValueFloat3", "FLOAT3"},
        {"constantValueFloat4", "FLOAT4"}, {"constantValueInt32", "INTEGER1"}, {"constantValueInt1", "INTEGER1"},
        {"constantValueInt2", "INTEGER2"}, {"constantValueInt3", "INTEGER3"}, {"constantValueInt4", "INTEGER4"},
        {"constantValueBool", "BOOLEAN"}, {"constantValueString", "STRING"}};
    if (const auto it = tags.find(v.name); it != tags.end()) {
        return it->second;
    }
    if (v.name == "dynamicValue") {
        if (const SbsXml* pns = v.child("paramNodes"); pns != nullptr && pns->kids.size() == 1) {
            static const std::map<std::string, std::string> gets{
                {"get_float1", "FLOAT1"},     {"get_float2", "FLOAT2"},     {"get_float3", "FLOAT3"},   {"get_float4", "FLOAT4"},
                {"get_integer1", "INTEGER1"}, {"get_integer2", "INTEGER2"}, {"get_integer3", "INTEGER3"}, {"get_integer4", "INTEGER4"},
                {"get_bool", "BOOLEAN"}};
            if (const auto it = gets.find(pns->kids[0]->childV("function")); it != gets.end()) {
                return it->second;
            }
        }
    }
    return {};
}
} // namespace

Result<void> DesignerCatalogue::ensureLoaded() {
    const std::lock_guard lock(mutex_);
    if (loaded_) {
        return {};
    }
    std::error_code ec;
    const fs::path rst = dir_ / "documentation" / "pythonapi" / "html" / "_sources" / "pythonapi" / "modules" / "sbs_compositing.rst.txt";
    std::vector<SbsNodeDef> atomic;
    if (fs::is_regular_file(rst, ec)) {
        std::ifstream in(rst, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        atomic = parseAtomic(text);
    }
    packages_ = dir_ / "packages";
    std::vector<SbsNodeDef> library;
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(packages_, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->is_regular_file(ec) && it->path().extension() == ".sbs") {
            files.push_back(it->path());
        }
    }
    std::sort(files.begin(), files.end());
    // A setting a node takes that the reference does not list (older names still in use) is learned from how Designer's own
    // packages set it, so a graph that uses one is not called wrong.
    const auto learn = [&](const std::string& filter, const std::string& name, const std::string& type) {
        for (SbsNodeDef& d : atomic) {
            if (d.name == filter) {
                if (d.setting(name) == nullptr) {
                    SbsSetting s;
                    s.id = name;
                    s.type = type;
                    s.label = name;
                    d.settings.push_back(std::move(s));
                }
                return;
            }
        }
    };
    for (const fs::path& f : files) {
        const auto size = fs::file_size(f, ec);
        if (ec || size > (16u << 20)) {
            continue;
        }
        std::ifstream in(f, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto root = parseSbsXml(text);
        if (!root) {
            continue;
        }
        const SbsXml* content = (*root)->child("content");
        if (content == nullptr) {
            continue;
        }
        std::vector<const SbsXml*> stack{content};
        while (!stack.empty()) {
            const SbsXml* e = stack.back();
            stack.pop_back();
            for (const auto& k : e->kids) {
                if (k->name == "graph") {
                    if (const SbsXml* cn = k->child("compNodes")) {
                        for (const SbsXml* node : cn->children("compNode")) {
                            const SbsXml* ci = node->child("compImplementation");
                            const SbsXml* cf = ci != nullptr ? ci->child("compFilter") : nullptr;
                            const SbsXml* ps = cf != nullptr ? cf->child("parameters") : nullptr;
                            if (ps == nullptr) {
                                continue;
                            }
                            for (const SbsXml* p : ps->children("parameter")) {
                                const SbsXml* pv = p->child("paramValue");
                                if (pv == nullptr || pv->kids.empty()) {
                                    continue;
                                }
                                std::string type = learnedType(*pv->kids[0]);
                                if (!type.empty()) {
                                    learn(cf->childV("filter"), p->childV("name"), type);
                                }
                            }
                        }
                    }
                    SbsNodeDef d = sbsGraphInterface(*k);
                    if (d.name.empty() || d.outputs.empty()) {
                        continue;
                    }
                    d.package = f.stem().string();
                    library.push_back(std::move(d));
                } else if (k->name == "group") {
                    stack.push_back(k.get());
                }
            }
        }
    }
    if (atomic.empty() && library.empty()) {
        return fail("Designer's node definitions were not found under '{}'", dir_.filename().string());
    }
    atomic_ = std::move(atomic);
    library_ = std::move(library);
    loaded_ = true;
    return {};
}

const SbsNodeDef* DesignerCatalogue::atomic(std::string_view name) const {
    for (const SbsNodeDef& d : atomic_) {
        if (d.name == name) {
            return &d;
        }
    }
    return nullptr;
}
const SbsNodeDef* DesignerCatalogue::library(std::string_view package, std::string_view graph) const {
    for (const SbsNodeDef& d : library_) {
        if (d.package == package && d.name == graph) {
            return &d;
        }
    }
    return nullptr;
}
std::vector<const SbsNodeDef*> DesignerCatalogue::libraryByName(std::string_view graph) const {
    std::vector<const SbsNodeDef*> out;
    for (const SbsNodeDef& d : library_) {
        if (d.name == graph) {
            out.push_back(&d);
        }
    }
    return out;
}

namespace {
std::string lowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}
std::vector<std::string> words(const std::string& q) {
    std::vector<std::string> out;
    std::string w;
    for (const char c : lowerAscii(q) + " ") {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            w += c;
        } else if (!w.empty()) {
            out.push_back(std::move(w));
            w.clear();
        }
    }
    return out;
}
} // namespace

Result<json> DesignerCatalogue::search(const std::string& query, const std::string& kind, int maxResults) {
    if (auto ok = ensureLoaded(); !ok) {
        return std::unexpected(ok.error());
    }
    if (!kind.empty() && kind != "atomic" && kind != "library") {
        return fail("kind is 'atomic' or 'library'");
    }
    const std::vector<std::string> ws = words(query);
    struct Hit {
        int score;
        const SbsNodeDef* def;
    };
    std::vector<Hit> hits;
    const auto consider = [&](const SbsNodeDef& d) {
        const std::string name = lowerAscii(d.name);
        const std::string label = lowerAscii(d.label);
        const std::string rest = lowerAscii(d.category + " " + d.description + " " + d.package);
        int score = 0;
        for (const std::string& w : ws) {
            int s = 0;
            if (name == w) {
                s = 12;
            } else if (name.find(w) != std::string::npos) {
                s = 8;
            } else if (label.find(w) != std::string::npos) {
                s = 6;
            } else if (rest.find(w) != std::string::npos) {
                s = 2;
            } else {
                score = -1;
                break;
            }
            score += s;
        }
        if (ws.empty()) {
            score = d.atomic ? 2 : 1;
        }
        if (score > 0) {
            hits.push_back({score + (d.atomic ? 1 : 0), &d});
        }
    };
    if (kind != "library") {
        for (const SbsNodeDef& d : atomic_) {
            consider(d);
        }
    }
    if (kind != "atomic") {
        for (const SbsNodeDef& d : library_) {
            consider(d);
        }
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    json results = json::array();
    for (std::size_t i = 0; i < hits.size() && static_cast<int>(i) < maxResults; ++i) {
        results.push_back(hits[i].def->toJson(false));
    }
    return json{{"results", results}, {"total", hits.size()}, {"shown", results.size()}};
}

Result<json> DesignerCatalogue::detail(const std::string& name, const std::string& package) {
    if (auto ok = ensureLoaded(); !ok) {
        return std::unexpected(ok.error());
    }
    if (package.empty()) {
        if (const SbsNodeDef* a = atomic(name)) {
            return a->toJson(true);
        }
        const auto many = libraryByName(name);
        if (many.size() == 1) {
            return many[0]->toJson(true);
        }
        if (many.size() > 1) {
            std::string list;
            for (const SbsNodeDef* d : many) {
                list += (list.empty() ? "" : ", ") + d->package;
            }
            return fail("'{}' is in several packages ({}): pass package", name, list);
        }
        return fail("there is no node '{}' in the catalogue: search for it by words", name);
    }
    if (const SbsNodeDef* d = library(package, name)) {
        return d->toJson(true);
    }
    return fail("there is no library graph '{}' in package '{}'", name, package);
}

} // namespace avgen::ai
