#include "ui/edit/param_tree.hpp"

#include "core/american.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/ui_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <tuple>
#include <unordered_map>

namespace avgen::ui::edit {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool isDigit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

// "Lamp 2" before "Lamp 10", whatever the case.
bool naturalLess(std::string_view a, std::string_view b) {
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < a.size() && j < b.size()) {
        if (isDigit(a[i]) && isDigit(b[j])) {
            while (i < a.size() && a[i] == '0') {
                ++i;
            }
            while (j < b.size() && b[j] == '0') {
                ++j;
            }
            std::size_t ie = i;
            std::size_t je = j;
            while (ie < a.size() && isDigit(a[ie])) {
                ++ie;
            }
            while (je < b.size() && isDigit(b[je])) {
                ++je;
            }
            if (ie - i != je - j) {
                return ie - i < je - j;
            }
            if (const int c = a.substr(i, ie - i).compare(b.substr(j, je - j)); c != 0) {
                return c < 0;
            }
            i = ie;
            j = je;
            continue;
        }
        const int x = std::tolower(static_cast<unsigned char>(a[i]));
        const int y = std::tolower(static_cast<unsigned char>(b[j]));
        if (x != y) {
            return x < y;
        }
        ++i;
        ++j;
    }
    return a.size() - i < b.size() - j;
}

// The top level, in the order a person works: the shot, the picture, the world, what is in it, what moves it. A group
// not named here follows, by name.
struct Root {
    std::string_view key;
    std::string_view title;
};
constexpr Root kRoots[] = {
    {"camera", "Main camera"},
    {"cameras", "Other cameras"},
    {"post", "Post-processing"},
    {"temporal", "Temporal"},
    {"scene", "Scene"},
    {"env", "Environment"},
    {"water", "Water"},
    {"palette", "Palette"},
    {"macros", "Macros"},
    {"layers", "Layers"},
    {"lights", "Lights"},
    {"lightrig", "Light rig"},
    {"nodes", "Objects"},
    {"root", "Whole scene"},
    {"fx", "Effects"},
    {"entity", "Characters"},
    {"staging", "Staging"},
    {"particles", "Particles"},
    {"procedural", "Procedural objects"},
    {"field", "Fields"},
    {"material", "Materials"},
    {"shader", "Shader"},
    {"sources", "Signal sources"},
    {"sonic", "Sound response"},
    {"music", "Music"},
};

// Groups whose members carry names somebody wrote: shown as written.
constexpr std::string_view kAuthored[] = {"nodes", "cameras", "lights", "entity", "particles", "procedural", "field", "material",
                                          "layers", "macros"};

std::string_view rootOf(std::string_view key) { return key.substr(0, key.find('/')); }

int rootRank(std::string_view key) {
    for (std::size_t i = 0; i < std::size(kRoots); ++i) {
        if (kRoots[i].key == key) {
            return static_cast<int>(i);
        }
    }
    return static_cast<int>(std::size(kRoots));
}

// What a person reaches for first in any group: what kind it is, then how much of it.
int leafRank(std::string_view path) {
    const std::string leaf = lower(parameterLeaf(path));
    for (const std::string_view k : {"mode", "type", "preset", "quality"}) {
        if (leaf == k) {
            return 0;
        }
    }
    for (const std::string_view k : {"intensity", "amount", "strength"}) {
        if (leaf == k) {
            return 1;
        }
    }
    return 2;
}

std::string firstWord(const std::string& label) { return lower(std::string_view(label).substr(0, label.find(' '))); }

// First what matters most, then the engine's order, with labels that start alike ("Fog colour", "Fog height") together.
void orderValues(std::vector<int>& list, const std::vector<ParamTree::Value>& values) {
    std::map<std::string, std::size_t> family;
    struct Rank {
        int leaf;
        std::size_t family;
        int id;
    };
    std::vector<Rank> ranks;
    ranks.reserve(list.size());
    for (const int v : list) {
        const ParamTree::Value& value = values[static_cast<std::size_t>(v)];
        const auto at = family.try_emplace(firstWord(value.label), family.size()).first;
        ranks.push_back({leafRank(value.path), at->second, v});
    }
    std::sort(ranks.begin(), ranks.end(), [](const Rank& a, const Rank& b) {
        return std::tie(a.leaf, a.family, a.id) < std::tie(b.leaf, b.family, b.id);
    });
    for (std::size_t i = 0; i < list.size(); ++i) {
        list[i] = ranks[i].id;
    }
}

std::vector<std::string> wordsOf(std::string_view search) {
    std::vector<std::string> out;
    std::string word;
    for (const char c : search) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            if (!word.empty()) {
                out.push_back(std::move(word));
                word.clear();
            }
        } else {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    if (!word.empty()) {
        out.push_back(std::move(word));
    }
    return out;
}

} // namespace

std::string groupTitle(std::string_view key) {
    const std::string_view root = rootOf(key);
    if (root == key) {
        if (const int r = rootRank(key); r < static_cast<int>(std::size(kRoots))) {
            return std::string(kRoots[static_cast<std::size_t>(r)].title);
        }
        return key.empty() ? std::string("Other") : kit::humaniseName(std::string(key));
    }
    const std::string segment(parameterLeaf(key));
    const bool second = key.find('/', root.size() + 1) == std::string_view::npos;
    if (second && std::find(std::begin(kAuthored), std::end(kAuthored), root) != std::end(kAuthored)) {
        return segment;
    }
    return kit::humaniseName(segment);
}

std::string withoutHeadings(std::string label, const std::vector<std::string>& headings) {
    for (const std::string& h : headings) {
        if (!h.empty() && label.size() > h.size() + 1 && label[h.size()] == ' ' && lower(std::string_view(label).substr(0, h.size())) == lower(h)) {
            label.erase(0, h.size() + 1);
            label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
        }
    }
    return label;
}

ParamTree ParamTree::build(const std::vector<ParamEntry>& entries) {
    ParamTree t;
    std::unordered_map<std::string, int> byKey;
    // The group a key names, its parents first.
    const std::function<int(const std::string&)> groupAt = [&](const std::string& key) -> int {
        if (const auto it = byKey.find(key); it != byKey.end()) {
            return it->second;
        }
        const std::size_t slash = key.rfind('/');
        const int parent = slash == std::string::npos ? -1 : groupAt(key.substr(0, slash));
        Group g;
        g.key = key;
        g.title = groupTitle(key);
        g.parent = parent;
        g.depth = parent < 0 ? 0 : t.groups_[static_cast<std::size_t>(parent)].depth + 1;
        const int id = static_cast<int>(t.groups_.size());
        t.groups_.push_back(std::move(g));
        (parent < 0 ? t.roots_ : t.groups_[static_cast<std::size_t>(parent)].groups).push_back(id);
        byKey.emplace(key, id);
        return id;
    };
    t.values_.reserve(entries.size());
    for (const ParamEntry& e : entries) {
        if (!t.paths_.insert(e.path).second) {
            continue;
        }
        const std::size_t slash = e.path.rfind('/');
        const int group = groupAt(slash == std::string::npos ? std::string{} : e.path.substr(0, slash));
        const int id = static_cast<int>(t.values_.size());
        t.values_.push_back(Value{.path = e.path, .label = e.label, .group = group, .words = {}});
        Group& g = t.groups_[static_cast<std::size_t>(group)];
        if (parameterLeaf(e.path) == "enabled" && g.gate < 0) {
            g.gate = id;
        } else {
            g.values.push_back(id);
        }
    }

    // A group of one value is that value, in the group above: "Journey distance", not a heading to open for one row.
    // Something with a name of its own (an object, a light, an effect) keeps its heading.
    std::vector<std::string> folded(t.values_.size());
    for (std::size_t i = t.groups_.size(); i-- > 0;) { // children come after their parents
        Group& g = t.groups_[i];
        const bool named = g.depth == 1 && (groupTitle(g.key) == parameterLeaf(g.key) || rootOf(g.key) == "fx");
        if (g.parent < 0 || named || !g.groups.empty() || g.values.size() + (g.gate >= 0 ? 1U : 0U) != 1) {
            continue;
        }
        const int v = g.gate >= 0 ? g.gate : g.values.front();
        const bool isSwitch = g.gate >= 0;
        Value& value = t.values_[static_cast<std::size_t>(v)];
        const std::string own = withoutHeadings(kit::readableLabel(value.label, value.path), {g.title});
        std::string label = g.title;
        if (!isSwitch) {
            const std::string tail = own.size() > 1 && std::isupper(static_cast<unsigned char>(own[1])) != 0 ? own : lower(own.substr(0, 1)) + own.substr(1);
            label += " " + tail;
        }
        folded[static_cast<std::size_t>(v)] = label;
        Group& up = t.groups_[static_cast<std::size_t>(g.parent)];
        std::erase(up.groups, static_cast<int>(i));
        up.values.push_back(v);
        value.group = g.parent;
        g.values.clear();
        g.gate = -1;
    }

    for (std::size_t i = 0; i < t.groups_.size(); ++i) {
        Group& g = t.groups_[i];
        std::vector<std::string> headings;
        for (int up = static_cast<int>(i); up >= 0; up = t.groups_[static_cast<std::size_t>(up)].parent) {
            headings.insert(headings.begin(), t.groups_[static_cast<std::size_t>(up)].title);
        }
        std::vector<std::string> said = headings; // what a row under them need not say
        if (rootOf(g.key) == "camera") {
            said.emplace_back("Camera");
        }
        std::string above;
        for (const std::string& h : headings) {
            above += " " + h;
        }
        std::map<std::string, int> used;
        const auto name = [&](int v) {
            Value& value = t.values_[static_cast<std::size_t>(v)];
            const std::string readable = kit::readableLabel(value.label, value.path);
            const std::string curated = curatedName(value.path);
            const std::string& fold = folded[static_cast<std::size_t>(v)];
            const std::string& whole = !curated.empty() ? curated : (fold.empty() ? readable : fold);
            // Every name the value is shown under: this one, a selection's section's, the engine's and the path.
            value.words = lower(fmt::format("{} {} {} {} {}{}{}", value.path, value.label, readable, fold, whole,
                                            curatedExtraWords(value.path), above));
            value.label = withoutHeadings(whole, said);
        };
        if (g.gate >= 0) {
            name(g.gate);
        }
        std::sort(g.values.begin(), g.values.end()); // the engine's order, whatever the folding appended
        for (const int v : g.values) {
            name(v);
            ++used[t.values_[static_cast<std::size_t>(v)].label];
        }
        // Two rows of a group never read the same: the first keeps the name, the name in the path tells the others apart.
        std::set<std::string> kept;
        for (const int v : g.values) {
            Value& value = t.values_[static_cast<std::size_t>(v)];
            if (used[value.label] > 1 && !kept.insert(value.label).second) {
                value.label = kit::humaniseName(std::string(parameterLeaf(value.path)));
            }
        }
        orderValues(g.values, t.values_);
        std::sort(g.groups.begin(), g.groups.end(), [&](int a, int b) {
            return naturalLess(t.groups_[static_cast<std::size_t>(a)].title, t.groups_[static_cast<std::size_t>(b)].title);
        });
    }
    std::sort(t.roots_.begin(), t.roots_.end(), [&](int a, int b) {
        const Group& x = t.groups_[static_cast<std::size_t>(a)];
        const Group& y = t.groups_[static_cast<std::size_t>(b)];
        const int rx = rootRank(x.key);
        const int ry = rootRank(y.key);
        return rx != ry ? rx < ry : naturalLess(x.title, y.title);
    });
    return t;
}

int ParamTree::find(std::string_view key) const {
    for (std::size_t i = 0; i < groups_.size(); ++i) {
        if (groups_[i].key == key) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::vector<std::string> ParamTree::under(std::string_view prefix) const {
    std::vector<std::string> out;
    for (const Value& v : values_) {
        if (std::string_view(v.path).starts_with(prefix)) {
            out.push_back(v.path);
        }
    }
    return out;
}

TreeLines treeLines(const ParamTree& tree, const TreeLinesOptions& o) {
    TreeLines out;
    const std::vector<std::string> words = wordsOf(o.search);
    const bool searching = !words.empty();
    const std::vector<ParamTree::Group>& groups = tree.groups();
    const std::vector<ParamTree::Value>& values = tree.values();

    std::vector<char> shown(values.size(), 0);
    std::vector<std::size_t> counts(groups.size(), 0);
    for (std::size_t v = 0; v < values.size(); ++v) {
        const ParamTree::Value& value = values[v];
        if ((o.skip != nullptr && o.skip->contains(value.path)) || (o.accept && !o.accept(value.path)) ||
            !std::all_of(words.begin(), words.end(), [&](const std::string& w) { return foundIn(value.words, w); })) {
            continue;
        }
        shown[v] = 1;
        ++counts[static_cast<std::size_t>(value.group)];
    }
    for (std::size_t g = groups.size(); g-- > 0;) { // children come after their parents
        if (groups[g].parent >= 0) {
            counts[static_cast<std::size_t>(groups[g].parent)] += counts[g];
        }
    }

    const auto isOpen = [&](const std::string& key) {
        const bool byDefault = searching || o.openByDefault;
        return o.isOpen ? o.isOpen(key, byDefault) : byDefault;
    };
    const auto rows = [&](const ParamTree::Group& g, int depth) {
        if (o.switchesAsRows && g.gate >= 0 && shown[static_cast<std::size_t>(g.gate)] != 0) {
            TreeLine l;
            l.depth = depth;
            l.row.path = values[static_cast<std::size_t>(g.gate)].path;
            l.row.label = values[static_cast<std::size_t>(g.gate)].label;
            out.lines.push_back(std::move(l));
        }
        for (const int v : g.values) {
            if (shown[static_cast<std::size_t>(v)] == 0) {
                continue;
            }
            const ParamTree::Value& value = values[static_cast<std::size_t>(v)];
            TreeLine l;
            l.depth = depth;
            l.row.path = value.path;
            l.row.label = value.label;
            l.gatedBy = g.gate >= 0 ? values[static_cast<std::size_t>(g.gate)].path : std::string{};
            out.lines.push_back(std::move(l));
        }
    };
    const std::function<void(int, int)> walk = [&](int id, int depth) {
        const ParamTree::Group& g = groups[static_cast<std::size_t>(id)];
        const std::size_t count = counts[static_cast<std::size_t>(id)];
        if (count == 0) {
            return;
        }
        TreeLine head;
        head.kind = TreeLine::Kind::Heading;
        head.depth = depth;
        // Inside a root the key is the rest of the path, so what is open on one object is open on the next one selected.
        head.key = o.keyPrefix + (o.root.empty() ? g.key : g.key.substr(o.root.size() + 1));
        head.title = g.title;
        head.count = count;
        head.open = isOpen(head.key);
        if (g.gate >= 0 && !o.switchesAsRows && (o.skip == nullptr || !o.skip->contains(values[static_cast<std::size_t>(g.gate)].path))) {
            head.gate = values[static_cast<std::size_t>(g.gate)].path;
        }
        if (g.depth == 1) {
            head.owner = ownerOf(g.key + "/");
            if (head.owner.kind != OwnerKind::Node && head.owner.kind != OwnerKind::Light) {
                head.owner = {};
            }
        } else if (g.key == "camera") {
            head.owner = {OwnerKind::Camera, {}};
        } else if (g.key == "env") {
            head.owner = {OwnerKind::Environment, {}};
        }
        const bool open = head.open;
        out.lines.push_back(std::move(head));
        if (open) {
            rows(g, depth + 1);
            for (const int child : g.groups) {
                walk(child, depth + 1);
            }
        }
    };
    if (o.root.empty()) {
        for (const int root : tree.roots()) {
            out.values += counts[static_cast<std::size_t>(root)];
            walk(root, o.depth);
        }
        return out;
    }
    const int root = tree.find(o.root);
    if (root < 0) {
        return out;
    }
    const ParamTree::Group& g = groups[static_cast<std::size_t>(root)];
    out.values = counts[static_cast<std::size_t>(root)];
    if (g.gate >= 0 && !o.switchesAsRows && shown[static_cast<std::size_t>(g.gate)] != 0) { // no heading of its own to sit in: the first row
        TreeLine l;
        l.depth = o.depth;
        l.row.path = values[static_cast<std::size_t>(g.gate)].path;
        l.row.label = values[static_cast<std::size_t>(g.gate)].label;
        out.lines.push_back(std::move(l));
    }
    rows(g, o.depth);
    for (const int child : g.groups) {
        walk(child, o.depth);
    }
    return out;
}

std::vector<TreeLine> sectionLines(const InspectorSection& section, const std::string& key, bool openByDefault,
                                   const std::function<bool(const std::string&, bool)>& isOpen) {
    std::vector<TreeLine> out;
    const auto open = [&](const std::string& k, bool byDefault) { return isOpen ? isOpen(k, byDefault) : byDefault; };
    TreeLine head;
    head.kind = TreeLine::Kind::Heading;
    head.key = key;
    head.title = section.title;
    head.count = section.rowCount();
    head.open = open(key, openByDefault);
    const bool shown = head.open;
    out.push_back(std::move(head));
    if (!shown) {
        return out;
    }
    for (const Group& g : section.groups) {
        int depth = 1;
        if (!g.title.empty()) {
            TreeLine sub;
            sub.kind = TreeLine::Kind::Heading;
            sub.depth = 1;
            sub.key = key + "/" + g.title;
            sub.title = g.title;
            sub.count = g.rows.size();
            sub.open = open(sub.key, g.open);
            sub.gate = g.gate;
            const bool subOpen = sub.open;
            out.push_back(std::move(sub));
            if (!subOpen) {
                continue;
            }
            depth = 2;
        }
        for (const RowSpec& r : g.rows) {
            if (r.path == g.gate) {
                continue; // in the heading
            }
            TreeLine l;
            l.depth = depth;
            l.row = r;
            l.gatedBy = g.gate;
            out.push_back(std::move(l));
        }
    }
    return out;
}

void markIgnoredCameraRows(std::vector<TreeLine>& lines, int cameraMode, bool explicitFov) {
    std::set<std::string> told;
    for (TreeLine& l : lines) {
        if (l.kind == TreeLine::Kind::Heading) {
            told.clear();
            continue;
        }
        if (!l.row.path.starts_with("camera/")) {
            continue;
        }
        const ParameterInertness inert = parameterInertness(l.row.path, cameraMode, explicitFov);
        l.row.ignored = inert.inert;
        if (!inert.inert) {
            continue;
        }
        const std::string why = std::string(inert.because) + ", and this belongs to " + std::string(inert.belongsTo);
        if (told.insert(why).second) {
            l.row.ignoredWhy = why;
            l.row.fix = RowFix{std::string(inert.fixPath), inert.fixValue, std::string(inert.fixLabel)};
        }
    }
}

} // namespace avgen::ui::edit
