#include "ui/shell/commands.hpp"

#include <algorithm>
#include <cctype>

namespace avgen::ui::shell {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// Named keys, in the spelling `label` prints. A one-character key is a letter, a digit or punctuation.
constexpr std::string_view kNamedKeys[] = {"Space", "Return", "Escape", "Delete", "Backspace", "Tab",  "Left",
                                           "Right", "Up",     "Down",   "Home",   "End",       "PageUp", "PageDown",
                                           "F1",    "F2",     "F3",     "F4",     "F5",        "F6",   "F7",
                                           "F8",    "F9",     "F10",    "F11",    "F12"};

std::optional<std::string> canonicalKey(std::string_view k) {
    if (k.size() == 1) {
        const unsigned char c = static_cast<unsigned char>(k[0]);
        if (std::isalpha(c)) {
            return std::string(1, static_cast<char>(std::toupper(c)));
        }
        if (std::isgraph(c)) {
            return std::string(k);
        }
        return std::nullopt;
    }
    for (const std::string_view named : kNamedKeys) {
        if (lower(named) == lower(k)) {
            return std::string(named);
        }
    }
    if (lower(k) == "enter") {
        return std::string("Return");
    }
    if (lower(k) == "esc") {
        return std::string("Escape");
    }
    return std::nullopt;
}

int matchScore(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return 1;
    }
    const std::string h = lower(haystack);
    const std::string n = lower(needle);
    if (h.starts_with(n)) {
        return 300;
    }
    if (const auto at = h.find(n); at != std::string::npos) {
        const bool wordStart = at == 0 || !std::isalnum(static_cast<unsigned char>(h[at - 1]));
        return wordStart ? 200 : 120;
    }
    std::size_t i = 0;
    for (const char c : h) {
        if (i < n.size() && c == n[i]) {
            ++i;
        }
    }
    return i == n.size() ? 50 : 0;
}

} // namespace

std::optional<KeyChord> KeyChord::parse(std::string_view text) {
    KeyChord chord;
    std::size_t start = 0;
    std::vector<std::string_view> parts;
    // "+" itself as a key ("Cmd++") is not supported; no command uses it.
    while (start <= text.size()) {
        const std::size_t plus = text.find('+', start);
        const std::size_t end = plus == std::string_view::npos ? text.size() : plus;
        parts.push_back(text.substr(start, end - start));
        if (plus == std::string_view::npos) {
            break;
        }
        start = plus + 1;
    }
    if (parts.empty()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string m = lower(parts[i]);
        const std::uint8_t bit = m == "cmd" || m == "command" ? kModCmd
                                 : m == "shift"               ? kModShift
                                 : m == "alt" || m == "opt" || m == "option" ? kModAlt
                                 : m == "ctrl" || m == "control" ? kModCtrl
                                                                 : 0;
        if (bit == 0 || (chord.mods & bit) != 0) {
            return std::nullopt;
        }
        chord.mods |= bit;
    }
    const auto key = canonicalKey(parts.back());
    if (!key) {
        return std::nullopt;
    }
    chord.key = *key;
    return chord;
}

std::string KeyChord::label() const {
    std::string out;
    if (mods & kModCmd) out += "Cmd+";
    if (mods & kModShift) out += "Shift+";
    if (mods & kModAlt) out += "Alt+";
    if (mods & kModCtrl) out += "Ctrl+";
    return out + key;
}

bool KeyChord::typingKey() const {
    if ((mods & (kModCmd | kModAlt | kModCtrl)) != 0 || key.size() != 1) {
        return false;
    }
    return std::isalnum(static_cast<unsigned char>(key[0])) != 0 || std::ispunct(static_cast<unsigned char>(key[0])) != 0;
}

std::string Scope::name() const {
    switch (kind) {
    case ScopeKind::Global: return "global";
    case ScopeKind::Viewport: return "viewport";
    case ScopeKind::Panel: return "panel:" + panel;
    case ScopeKind::Text: return "text";
    }
    return "global";
}

bool runsUnderModal(const Command& command) {
    return command.scope.kind == ScopeKind::Text || command.id == "studio.settings";
}

bool scopesOverlap(const Scope& a, const Scope& b) {
    return a == b || a.kind == ScopeKind::Global || b.kind == ScopeKind::Global;
}

Result<void> CommandRegistry::add(Command command) {
    if (command.id.empty() || command.label.empty()) {
        return fail("a command needs an id and a label");
    }
    if (commands_.contains(command.id)) {
        return fail("command '{}' is registered twice", command.id);
    }
    for (const KeyChord& k : command.keys) {
        if (command.scope.kind == ScopeKind::Global && k.typingKey()) {
            return fail("command '{}': '{}' is a typing key, which may only be bound in a viewport or panel scope "
                        "(file commands carry a modifier)",
                        command.id, k.label());
        }
        for (const auto& [otherId, other] : commands_) {
            if (!scopesOverlap(command.scope, other.scope)) {
                continue;
            }
            if (std::find(other.keys.begin(), other.keys.end(), k) != other.keys.end()) {
                return fail("command '{}': {} is already '{}' in an overlapping scope ({} and {})", command.id,
                            k.label(), otherId, command.scope.name(), other.scope.name());
            }
        }
    }
    order_.push_back(command.id);
    std::string id = command.id;
    commands_.emplace(std::move(id), std::move(command));
    return {};
}

bool CommandRegistry::rebind(std::string_view id, std::function<void()> run, std::function<session::Gate()> gate) {
    const auto it = commands_.find(id);
    if (it == commands_.end() || !run) {
        return false;
    }
    it->second.run = std::move(run);
    if (gate) {
        it->second.gate = std::move(gate);
    }
    return true;
}

void CommandRegistry::remove(std::string_view id) {
    if (const auto it = commands_.find(id); it != commands_.end()) {
        commands_.erase(it);
        std::erase(order_, std::string(id));
    }
}

const Command* CommandRegistry::find(std::string_view id) const {
    const auto it = commands_.find(id);
    return it == commands_.end() ? nullptr : &it->second;
}

std::vector<const Command*> CommandRegistry::all() const {
    std::vector<const Command*> out;
    out.reserve(order_.size());
    for (const std::string& id : order_) {
        out.push_back(&commands_.find(id)->second);
    }
    return out;
}

std::vector<const Command*> CommandRegistry::inCategory(std::string_view category) const {
    std::vector<const Command*> out;
    for (const Command* c : all()) {
        if (c->category == category) {
            out.push_back(c);
        }
    }
    return out;
}

std::vector<std::string> CommandRegistry::menus() const {
    std::vector<std::string> out;
    for (const Command* c : all()) {
        if (!c->menu.empty() && std::find(out.begin(), out.end(), c->menu) == out.end()) {
            out.push_back(c->menu);
        }
    }
    return out;
}

std::vector<const Command*> CommandRegistry::inMenu(std::string_view menu) const {
    std::vector<const Command*> out;
    for (const Command* c : all()) {
        if (c->menu == menu) {
            out.push_back(c);
        }
    }
    return out;
}

std::vector<KeyConflict> CommandRegistry::conflicts() const {
    std::vector<KeyConflict> out;
    const auto list = all();
    for (std::size_t i = 0; i < list.size(); ++i) {
        for (std::size_t j = i + 1; j < list.size(); ++j) {
            if (!scopesOverlap(list[i]->scope, list[j]->scope)) {
                continue;
            }
            for (const KeyChord& k : list[i]->keys) {
                if (std::find(list[j]->keys.begin(), list[j]->keys.end(), k) != list[j]->keys.end()) {
                    out.push_back(KeyConflict{k, list[i]->id, list[j]->id});
                }
            }
        }
    }
    return out;
}

const Command* CommandRegistry::resolve(const KeyChord& chord, const FocusState& focus) const {
    const Command* text = nullptr;
    const Command* panel = nullptr;
    const Command* viewport = nullptr;
    const Command* global = nullptr;
    for (const auto& [id, c] : commands_) {
        if (std::find(c.keys.begin(), c.keys.end(), chord) == c.keys.end()) {
            continue;
        }
        switch (c.scope.kind) {
        case ScopeKind::Text: text = focus.textEditing ? &c : text; break;
        case ScopeKind::Panel: panel = !focus.textEditing && c.scope.panel == focus.panel ? &c : panel; break;
        case ScopeKind::Viewport: viewport = !focus.textEditing && focus.viewportFocused ? &c : viewport; break;
        case ScopeKind::Global: global = &c; break;
        }
    }
    if (text != nullptr) return text;
    if (panel != nullptr) return panel;
    if (viewport != nullptr) return viewport;
    if (global != nullptr && focus.textEditing && (chord.mods & (kModCmd | kModAlt | kModCtrl)) == 0) {
        return nullptr; // Space, Delete and the arrows belong to the field being typed into
    }
    return global;
}

session::Gate CommandRegistry::gateOf(const Command& command, const GateContext& ctx) const {
    std::vector<session::Gate> gates;
    if (ctx.showActive && !command.liveSafe) {
        gates.push_back(session::Gate{session::GateState::Busy, "Not during a show", "Waits for the show to stop"});
    }
    if (ctx.toolGate) {
        for (const session::ToolId& t : command.tools) {
            gates.push_back(ctx.toolGate(t));
        }
    }
    if (!command.run) {
        gates.push_back(session::Gate{session::GateState::Disabled, "Not available", {}});
    }
    if (command.gate) {
        gates.push_back(command.gate());
    }
    return session::combine(gates);
}

session::Gate CommandRegistry::invoke(std::string_view id, const GateContext& ctx) const {
    const Command* c = find(id);
    if (c == nullptr) {
        return session::Gate{session::GateState::Hidden, "no such command", {}};
    }
    session::Gate g = gateOf(*c, ctx);
    if (g.enabled()) {
        c->run();
    } else {
        refused(*c, g);
    }
    return g;
}

std::vector<PaletteMatch> CommandRegistry::search(std::string_view query, bool liveOnly, std::size_t limit) const {
    std::vector<PaletteMatch> out;
    for (const Command* c : all()) {
        if (liveOnly && !c->liveSafe) {
            continue;
        }
        const int score = std::max({matchScore(c->label, query), matchScore(c->category + ": " + c->label, query) - 10,
                                    matchScore(c->id, query) - 20});
        if (score > 0) {
            out.push_back(PaletteMatch{c, score});
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const PaletteMatch& a, const PaletteMatch& b) { return a.score > b.score; });
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}

} // namespace avgen::ui::shell
