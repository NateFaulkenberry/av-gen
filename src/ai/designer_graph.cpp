#include "ai/designer_graph.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <sstream>

namespace avgen::ai {
using nlohmann::json;

namespace {

// ---- reading a graph --------------------------------------------------------------------------------------------------

std::vector<SbsXml*> graphsOf(SbsXml& root) {
    std::vector<SbsXml*> out;
    SbsXml* content = root.child("content");
    if (content == nullptr) {
        return out;
    }
    std::vector<SbsXml*> stack{content};
    while (!stack.empty()) {
        SbsXml* e = stack.back();
        stack.pop_back();
        for (auto& k : e->kids) {
            if (k->name == "graph") {
                out.push_back(k.get());
            } else if (k->name == "group") {
                stack.push_back(k.get());
            }
        }
    }
    return out;
}

enum class Kind { Filter, Instance, Input, Output, Other };

struct NodeInfo {
    SbsXml* el = nullptr;
    std::string uid;
    Kind kind = Kind::Other;
    std::string type; // filter name; instance graph path; the output uid of an output bridge; the entry uid of an input bridge
    SbsXml* impl = nullptr;
};

NodeInfo nodeInfo(SbsXml& n) {
    NodeInfo i;
    i.el = &n;
    i.uid = n.childV("uid");
    SbsXml* ci = n.child("compImplementation");
    if (ci == nullptr || ci->kids.empty()) {
        return i;
    }
    SbsXml* impl = ci->kids[0].get();
    i.impl = impl;
    if (impl->name == "compFilter") {
        i.kind = Kind::Filter;
        i.type = impl->childV("filter");
    } else if (impl->name == "compInstance") {
        i.kind = Kind::Instance;
        i.type = impl->childV("path");
    } else if (impl->name == "compOutputBridge") {
        i.kind = Kind::Output;
        i.type = impl->childV("output");
    } else if (impl->name == "compInputBridge") {
        i.kind = Kind::Input;
        i.type = impl->childV("entry");
    }
    return i;
}

std::vector<NodeInfo> nodesOf(SbsXml& graph) {
    std::vector<NodeInfo> out;
    if (SbsXml* cn = graph.child("compNodes")) {
        for (SbsXml* n : cn->children("compNode")) {
            out.push_back(nodeInfo(*n));
        }
    }
    return out;
}

struct OutInfo {
    std::string uid;
    std::string comptype;
    std::string name; // an instance's graph output identifier
};

std::vector<OutInfo> outputsOfNode(const NodeInfo& n) {
    std::vector<OutInfo> out;
    if (const SbsXml* cos = n.el->child("compOutputs")) {
        for (const SbsXml* co : cos->children("compOutput")) {
            out.push_back({co->childV("uid"), co->childV("comptype"), {}});
        }
    }
    if (n.kind == Kind::Instance && n.impl != nullptr) {
        if (const SbsXml* obs = n.impl->child("outputBridgings")) {
            for (const SbsXml* ob : obs->children("outputBridging")) {
                const std::string uid = ob->childV("uid");
                for (OutInfo& o : out) {
                    if (o.uid == uid) {
                        o.name = ob->childV("identifier");
                    }
                }
            }
        }
    }
    return out;
}

bool isImageType(const std::string& comptype) { return comptype.empty() || comptype == "1" || comptype == "2"; }

// pkg:///clouds_2?dependency=103 -> {"clouds_2", "103"}
std::pair<std::string, std::string> splitInstancePath(const std::string& path) {
    std::string p = path;
    if (p.rfind("pkg:///", 0) == 0) {
        p.erase(0, 7);
    } else if (p.rfind("pkg://", 0) == 0) {
        p.erase(0, 6);
    }
    const std::size_t q = p.find('?');
    std::string dep;
    if (q != std::string::npos) {
        const std::string rest = p.substr(q + 1);
        p.erase(q);
        if (rest.rfind("dependency=", 0) == 0) {
            dep = rest.substr(11);
        }
    }
    return {p, dep};
}

std::string stemOfPackageFile(const std::string& filename) {
    if (filename.rfind("sbs://", 0) != 0) {
        return {};
    }
    std::string s = filename.substr(6);
    if (s.size() > 4 && s.substr(s.size() - 4) == ".sbs") {
        s.erase(s.size() - 4);
    }
    return s;
}

// Settings a node takes whatever its type: Designer's common authoring values.
bool commonParam(const std::string& n) {
    static const std::set<std::string> common{"outputsize", "format",    "pixelsize",   "pixelratio", "tiling",
                                              "randomseed", "$outputsize", "$format",  "$pixelsize", "$pixelratio",
                                              "$tiling",    "$randomseed"};
    return common.count(n) != 0;
}

// A common setting as a typed setting, as Designer's own packages write each one.
const SbsSetting* commonSetting(const std::string& n) {
    static const std::map<std::string, SbsSetting> all = [] {
        std::map<std::string, SbsSetting> m;
        const std::pair<const char*, const char*> kinds[] = {{"outputsize", "INTEGER2"}, {"format", "INTEGER1"},
                                                             {"pixelsize", "FLOAT2"},    {"pixelratio", "INTEGER1"},
                                                             {"tiling", "INTEGER1"},     {"randomseed", "INTEGER1"}};
        for (const auto& [k, t] : kinds) {
            SbsSetting st;
            st.type = t;
            st.id = k;
            m[k] = st;
            st.id = std::string("$") + k;
            m[st.id] = st;
        }
        return m;
    }();
    const auto it = all.find(n);
    return it == all.end() ? nullptr : &it->second;
}

const char* valueTag(const std::string& type) {
    if (type == "FLOAT1") return "constantValueFloat1";
    if (type == "FLOAT2") return "constantValueFloat2";
    if (type == "FLOAT3") return "constantValueFloat3";
    if (type == "FLOAT4") return "constantValueFloat4";
    if (type == "INTEGER1") return "constantValueInt32";
    if (type == "INTEGER2") return "constantValueInt2";
    if (type == "INTEGER3") return "constantValueInt3";
    if (type == "INTEGER4") return "constantValueInt4";
    if (type == "BOOLEAN") return "constantValueBool";
    if (type == "STRING") return "constantValueString";
    return "";
}

// A constant's tag as the type it holds.
std::string typeOfTag(const std::string& tag) {
    if (tag == "constantValueFloat1") return "FLOAT1";
    if (tag == "constantValueFloat2") return "FLOAT2";
    if (tag == "constantValueFloat3") return "FLOAT3";
    if (tag == "constantValueFloat4") return "FLOAT4";
    if (tag == "constantValueInt32" || tag == "constantValueInt1") return "INTEGER1";
    if (tag == "constantValueInt2") return "INTEGER2";
    if (tag == "constantValueInt3") return "INTEGER3";
    if (tag == "constantValueInt4") return "INTEGER4";
    if (tag == "constantValueBool") return "BOOLEAN";
    if (tag == "constantValueString") return "STRING";
    return {};
}

int arityOf(const std::string& type) {
    if (type.size() == 6 && type.rfind("FLOAT", 0) == 0) return type[5] - '0';
    if (type.size() == 8 && type.rfind("INTEGER", 0) == 0) return type[7] - '0';
    return 1;
}

std::vector<std::string> splitSpaces(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) {
        out.push_back(w);
    }
    return out;
}

bool numberText(const std::string& s, bool integer) {
    if (s.empty()) {
        return false;
    }
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    if (end == nullptr || *end != '\0' || !std::isfinite(d)) {
        return false;
    }
    return !integer || d == std::floor(d);
}

// What a node's value element holds, for the map: a number, a list, a flag, a string, or "=setting" for a value that reads a
// setting of the graph, "(function)" for anything else computed.
json valueJson(const SbsXml& pv, std::string* readsSetting = nullptr) {
    if (pv.kids.empty()) {
        return nullptr;
    }
    const SbsXml& c = *pv.kids[0];
    if (c.name == "dynamicValue") {
        std::string reads;
        int gets = 0;
        int others = 0;
        std::vector<const SbsXml*> stack{&c};
        while (!stack.empty()) {
            const SbsXml* e = stack.back();
            stack.pop_back();
            if (e->name == "funcData") {
                const SbsXml* cv = e->child("constantValue");
                const std::string n = e->childV("name");
                if (n.rfind("get_", 0) == 0 && cv != nullptr && cv->child("constantValueString") != nullptr) {
                    reads = cv->child("constantValueString")->v();
                    ++gets;
                } else if (n == "instance" || n.rfind("get_", 0) != 0) {
                    ++others;
                }
            }
            for (const auto& k : e->kids) {
                stack.push_back(k.get());
            }
        }
        if (gets == 1 && others == 0 && c.child("paramNodes") != nullptr && c.child("paramNodes")->kids.size() == 1) {
            if (readsSetting != nullptr) {
                *readsSetting = reads;
            }
            return "=" + reads;
        }
        if (gets > 0 && readsSetting != nullptr) {
            *readsSetting = reads;
        }
        return gets > 0 ? json("(function of " + reads + ")") : json("(function)");
    }
    const std::string type = typeOfTag(c.name);
    const std::string v = c.v();
    if (type.empty()) {
        return v;
    }
    const std::vector<std::string> parts = splitSpaces(v);
    const auto one = [&](const std::string& p) -> json {
        if (type == "BOOLEAN") {
            return p == "1" || p == "true";
        }
        if (type == "STRING") {
            return p;
        }
        char* end = nullptr;
        const double d = std::strtod(p.c_str(), &end);
        if (type.rfind("INTEGER", 0) == 0) {
            return static_cast<long long>(d);
        }
        return std::round(d * 1e6) / 1e6;
    };
    if (type == "STRING") {
        return v.size() > 80 ? v.substr(0, 80) + "..." : v;
    }
    if (arityOf(type) == 1) {
        return parts.empty() ? json(nullptr) : one(parts[0]);
    }
    json a = json::array();
    for (const std::string& p : parts) {
        a.push_back(one(p));
    }
    return a;
}

// ---- the check --------------------------------------------------------------------------------------------------------

class Checker {
public:
    Checker(SbsXml& root, DesignerCatalogue* cat) : root_(root), cat_(cat) {
        if (cat_ != nullptr && !cat_->ensureLoaded()) {
            cat_ = nullptr;
        }
        for (SbsXml* g : graphsOf(root_)) {
            own_.emplace(g->childV("identifier"), sbsGraphInterface(*g));
        }
        if (const SbsXml* ds = std::as_const(root_).child("dependencies")) {
            for (const SbsXml* d : ds->children("dependency")) {
                deps_[d->childV("uid")] = d->childV("filename");
            }
        }
    }

    // The definition an instance's path names: null when it cannot be known (a project file, or no catalogue).
    const SbsNodeDef* instanceDef(const std::string& path, bool* unknownLibrary = nullptr) const {
        const auto [name, dep] = splitInstancePath(path);
        if (dep.empty()) {
            const auto it = own_.find(name);
            return it != own_.end() ? &it->second : nullptr;
        }
        const auto d = deps_.find(dep);
        if (d == deps_.end()) {
            return nullptr;
        }
        if (d->second == "?himself") {
            const auto it = own_.find(name);
            return it != own_.end() ? &it->second : nullptr;
        }
        const std::string stem = stemOfPackageFile(d->second);
        if (stem.empty() || cat_ == nullptr) {
            return nullptr;
        }
        const SbsNodeDef* def = cat_->library(stem, name);
        if (def == nullptr && unknownLibrary != nullptr) {
            *unknownLibrary = true;
        }
        return def;
    }
    const SbsNodeDef* filterDef(const std::string& name) const { return cat_ != nullptr ? cat_->atomic(name) : nullptr; }
    bool haveCatalogue() const { return cat_ != nullptr; }

    void run(std::vector<SbsProblem>& out) {
        std::set<std::string> graphIds;
        for (SbsXml* g : graphsOf(root_)) {
            const std::string id = g->childV("identifier");
            if (!graphIds.insert(id).second) {
                out.push_back({"error", id, "graph " + id, "two graphs are called '" + id + "'"});
            }
            checkGraph(*g, out);
        }
    }

private:
    void add(std::vector<SbsProblem>& out, const char* sev, const std::string& graph, const std::string& where,
             std::string message) const {
        out.push_back({sev, graph, where, std::move(message)});
    }

    static bool functionDriven(const SbsXml& parameter) {
        const SbsXml* pv = parameter.child("paramValue");
        return pv != nullptr && !pv->kids.empty() && pv->kids[0]->name == "dynamicValue";
    }

    static std::string list(const std::vector<std::string>& ids, std::size_t cap = 12) {
        std::string s;
        for (std::size_t i = 0; i < ids.size() && i < cap; ++i) {
            s += (i ? ", " : "") + ids[i];
        }
        if (ids.size() > cap) {
            s += fmt::format(", ... ({} more)", ids.size() - cap);
        }
        return s;
    }

    void checkValue(std::vector<SbsProblem>& out, const std::string& gid, const std::string& where, const std::string& name,
                    const SbsXml& paramValue, const SbsSetting* st, const std::map<std::string, SbsSetting>& graphSettings) const {
        if (paramValue.kids.empty()) {
            return;
        }
        const SbsXml& c = *paramValue.kids[0];
        if (c.name == "dynamicValue") {
            // Only the plain read a person or this tool writes (one node reading one setting) is checked: a longer
            // expression can read variables of its own, and a node's hidden values (names with $ or #) are Designer's.
            const SbsXml* pns = c.child("paramNodes");
            if (st == nullptr || pns == nullptr || pns->kids.size() != 1 || name == "renderroi" || name == "tilingroi") {
                return;
            }
            const SbsXml* fds = pns->kids[0]->child("funcDatas");
            for (const SbsXml* fd : fds != nullptr ? std::as_const(*fds).children("funcData") : std::vector<const SbsXml*>{}) {
                const std::string fn = fd->childV("name");
                static const std::set<std::string> gets{"get_float1",   "get_float2",   "get_float3",   "get_float4", "get_integer1",
                                                        "get_integer2", "get_integer3", "get_integer4", "get_bool"};
                const SbsXml* cv = fd->child("constantValue");
                if (gets.count(fn) != 0 && cv != nullptr && cv->child("constantValueString") != nullptr) {
                    const std::string sid = cv->child("constantValueString")->v();
                    if (!sid.empty() && sid[0] != '$' && sid[0] != '#' && graphSettings.count(sid) == 0) {
                        add(out, "error", gid, where, fmt::format("'{}' reads the setting '{}', which the graph does not have", name, sid));
                    }
                }
            }
            return;
        }
        if (st == nullptr) {
            return;
        }
        const std::string held = typeOfTag(c.name);
        if (held.empty()) {
            return;
        }
        if (held != st->type) {
            add(out, "error", gid, where, fmt::format("'{}' is {} but was given a {} value", name, st->type, held));
            return;
        }
        const std::vector<std::string> parts = splitSpaces(c.v());
        const bool integer = st->type.rfind("INTEGER", 0) == 0;
        const bool number = st->type != "STRING" && st->type != "BOOLEAN";
        if (number) {
            bool ok = static_cast<int>(parts.size()) == arityOf(st->type);
            for (const std::string& p : parts) {
                ok = ok && numberText(p, integer);
            }
            if (!ok) {
                add(out, "error", gid, where,
                    fmt::format("'{}' is {} ({} number(s)) but its value is '{}'", name, st->type, arityOf(st->type), c.v()));
            }
        }
    }

    void checkGraph(SbsXml& graph, std::vector<SbsProblem>& out) const {
        const std::string gid = graph.childV("identifier");
        // exposed settings, image inputs, outputs
        std::map<std::string, SbsSetting> settings;
        std::map<std::string, std::string> imageInputUids;  // uid -> identifier
        std::set<std::string> allInputUids;
        std::map<std::string, std::string> outputUids;      // uid -> identifier
        std::set<std::string> seenIds;
        if (const SbsXml* pis = graph.child("paraminputs")) {
            const SbsNodeDef iface = sbsGraphInterface(graph);
            for (const SbsSetting& s : iface.settings) {
                settings.emplace(s.id, s);
            }
            for (const SbsXml* pi : pis->children("paraminput")) {
                const std::string id = pi->childV("identifier");
                if (!seenIds.insert(id).second) {
                    add(out, "error", gid, "input " + id, fmt::format("two inputs are called '{}'", id));
                }
                const std::string t = pi->childV("type");
                allInputUids.insert(pi->childV("uid"));
                if (t == "1" || t == "2") {
                    imageInputUids[pi->childV("uid")] = id;
                }
            }
        }
        if (const SbsXml* gos = graph.child("graphOutputs")) {
            for (const SbsXml* o : gos->children("graphoutput")) {
                const std::string id = o->childV("identifier");
                if (!seenIds.insert("out:" + id).second) {
                    add(out, "error", gid, "output " + id, fmt::format("two outputs are called '{}'", id));
                }
                outputUids[o->childV("uid")] = id;
            }
        }
        const std::vector<NodeInfo> nodes = nodesOf(graph);
        std::map<std::string, const NodeInfo*> byUid;
        for (const NodeInfo& n : nodes) {
            if (n.uid.empty()) {
                add(out, "error", gid, "a node", "a node has no uid");
                continue;
            }
            if (!byUid.emplace(n.uid, &n).second) {
                add(out, "error", gid, "node " + n.uid, fmt::format("two nodes have the id {}", n.uid));
            }
        }
        std::set<std::string> fedOutputs;
        std::map<std::string, std::set<std::string>> readers; // node -> nodes it reads
        for (const NodeInfo& n : nodes) {
            const std::string where = "node " + n.uid;
            const SbsNodeDef* def = nullptr;
            std::vector<std::string> validInputs;
            bool checkInputs = true;
            switch (n.kind) {
            case Kind::Filter:
                def = filterDef(n.type);
                if (def == nullptr && haveCatalogue()) {
                    add(out, "error", gid, where, fmt::format("'{}' is not a node type Designer has", n.type));
                }
                if (def != nullptr) {
                    for (const SbsPort& p : def->inputs) {
                        validInputs.push_back(p.id);
                    }
                    checkInputs = def->note.empty();
                } else {
                    checkInputs = false;
                }
                break;
            case Kind::Instance: {
                bool unknownLib = false;
                def = instanceDef(n.type, &unknownLib);
                if (unknownLib) {
                    add(out, "error", gid, where, fmt::format("'{}' is not a library graph Designer has", n.type));
                }
                if (def != nullptr) {
                    for (const SbsPort& p : def->inputs) {
                        validInputs.push_back(p.id);
                    }
                    for (const SbsSetting& s : def->settings) {
                        if (s.connectable) {
                            validInputs.push_back(s.id);
                        }
                    }
                } else {
                    checkInputs = false;
                }
                break;
            }
            case Kind::Output:
                validInputs = {"inputNodeOutput"};
                if (outputUids.count(n.type) == 0) {
                    add(out, "error", gid, where, fmt::format("this output bridge names output {}, which the graph does not have", n.type));
                }
                break;
            case Kind::Input:
                checkInputs = true;
                if (allInputUids.count(n.type) == 0) {
                    add(out, "error", gid, where, fmt::format("this input bridge names input {}, which the graph does not have", n.type));
                }
                break;
            case Kind::Other:
                checkInputs = false;
                break;
            }
            // settings
            if (n.impl != nullptr && (n.kind == Kind::Filter || n.kind == Kind::Instance)) {
                std::set<std::string> seenParams;
                if (const SbsXml* ps = n.impl->child("parameters")) {
                    for (const SbsXml* p : ps->children("parameter")) {
                        const std::string pname = p->childV("name");
                        if (!seenParams.insert(pname).second) {
                            add(out, "error", gid, where, fmt::format("'{}' is set twice", pname));
                        }
                        const SbsSetting* st = nullptr;
                        if (def != nullptr) {
                            st = def->setting(pname);
                            if (st == nullptr && !commonParam(pname) && n.kind == Kind::Filter && def->note.empty()) {
                                std::vector<std::string> names;
                                for (const SbsSetting& s : def->settings) {
                                    names.push_back(s.id);
                                }
                                add(out, "error", gid, where,
                                    fmt::format("{} has no setting '{}' (it has {})", n.type, pname, list(names)));
                            } else if (st == nullptr && !commonParam(pname) && n.kind == Kind::Instance && !functionDriven(*p)) {
                                std::vector<std::string> names;
                                for (const SbsSetting& s : def->settings) {
                                    names.push_back(s.id);
                                }
                                // the compiler only warns about a name an instance does not have, and Designer's own files
                                // keep stale ones
                                add(out, "warning", gid, where,
                                    fmt::format("{} has no setting '{}' (it has {})", def->name, pname, list(names)));
                            }
                        }
                        if (const SbsXml* pv = p->child("paramValue")) {
                            checkValue(out, gid, where, pname, *pv, st, settings);
                        }
                    }
                }
            }
            // connections
            std::set<std::string> seenConn;
            if (const SbsXml* cs = n.el->child("connections")) {
                for (const SbsXml* c : cs->children("connection")) {
                    const std::string input = c->childV("identifier");
                    const std::string ref = c->childV("connRef");
                    const std::string refOut = c->childV("connRefOutput");
                    if (!seenConn.insert(input).second) {
                        add(out, "error", gid, where, fmt::format("input '{}' is connected twice", input));
                    }
                    if (checkInputs && input.rfind('#', 0) != 0 &&
                        std::find(validInputs.begin(), validInputs.end(), input) == validInputs.end()) {
                        add(out, "error", gid, where,
                            fmt::format("{} has no input '{}'{}", def != nullptr ? def->name : n.type, input,
                                        validInputs.empty() ? std::string(" (it takes no image input)")
                                                            : " (its inputs: " + list(validInputs) + ")"));
                    }
                    const auto src = byUid.find(ref);
                    if (src == byUid.end()) {
                        add(out, "error", gid, where, fmt::format("input '{}' reads node {}, which is not in the graph", input, ref));
                        continue;
                    }
                    readers[n.uid].insert(ref);
                    const std::vector<OutInfo> outs = outputsOfNode(*src->second);
                    const OutInfo* chosen = nullptr;
                    if (refOut.empty()) {
                        if (outs.size() == 1) {
                            chosen = &outs[0];
                        } else if (outs.size() > 1) {
                            add(out, "error", gid, where, fmt::format("input '{}' reads node {}, which has {} outputs: name one", input, ref, outs.size()));
                            continue;
                        }
                    } else {
                        for (const OutInfo& o : outs) {
                            if (o.uid == refOut) {
                                chosen = &o;
                            }
                        }
                        if (chosen == nullptr) {
                            add(out, "error", gid, where, fmt::format("input '{}' reads output {} of node {}, which has no such output", input, refOut, ref));
                            continue;
                        }
                    }
                    if (src->second->kind == Kind::Output) {
                        add(out, "error", gid, where, fmt::format("input '{}' reads node {}, an output bridge, which has no output", input, ref));
                        continue;
                    }
                    // a value cannot feed an image input and an image cannot feed a value
                    const bool wantsImage = n.kind == Kind::Filter ||
                                            (def != nullptr && def->input(input) != nullptr);
                    const bool wantsValue = n.kind == Kind::Instance && def != nullptr && def->input(input) == nullptr &&
                                            def->setting(input) != nullptr;
                    if (chosen != nullptr && input.rfind('#', 0) != 0) {
                        const bool image = isImageType(chosen->comptype);
                        if (wantsImage && !image && n.kind != Kind::Instance && (def == nullptr || (def->note.empty() && def->name != "passthrough"))) {
                            add(out, "error", gid, where, fmt::format("input '{}' wants an image but node {} makes a value", input, ref));
                        } else if (wantsValue && image) {
                            add(out, "error", gid, where, fmt::format("input '{}' wants a value but node {} makes an image", input, ref));
                        }
                    }
                    if (n.kind == Kind::Instance && def != nullptr && def->input(input) == nullptr) {
                        if (const SbsSetting* st = def->setting(input); st != nullptr && !st->connectable) {
                            add(out, "error", gid, where,
                                fmt::format("'{}' is a setting, not an image input: set it, do not connect it", input));
                        }
                    }
                    if (n.kind == Kind::Output) {
                        fedOutputs.insert(n.type);
                    }
                }
            }
            if (n.kind == Kind::Output && fedOutputs.count(n.type) == 0 && outputUids.count(n.type) != 0) {
                add(out, "warning", gid, where, fmt::format("output '{}' is not connected to anything: it renders as transparent black", outputUids.at(n.type)));
            }
        }
        // an output with no bridge at all
        std::set<std::string> bridged;
        for (const NodeInfo& n : nodes) {
            if (n.kind == Kind::Output) {
                bridged.insert(n.type);
            }
        }
        for (const auto& [uid, id] : outputUids) {
            if (bridged.count(uid) == 0) {
                add(out, "warning", gid, "output " + id, fmt::format("output '{}' has no output node: it renders as transparent black", id));
            }
        }
        // cycles
        std::map<std::string, int> state;
        std::string cyc;
        std::function<bool(const std::string&)> visit = [&](const std::string& u) {
            state[u] = 1;
            for (const std::string& r : readers[u]) {
                if (state[r] == 1) {
                    cyc = r;
                    return true;
                }
                if (state[r] == 0 && visit(r)) {
                    return true;
                }
            }
            state[u] = 2;
            return false;
        };
        for (const NodeInfo& n : nodes) {
            if (state[n.uid] == 0 && visit(n.uid)) {
                add(out, "error", gid, "node " + cyc, fmt::format("the connections form a loop through node {}", cyc));
                break;
            }
        }
        // root outputs
        if (const SbsXml* root = graph.child("root")) {
            if (const SbsXml* ros = root->child("rootOutputs")) {
                for (const SbsXml* ro : ros->children("rootOutput")) {
                    if (outputUids.count(ro->childV("output")) == 0) {
                        add(out, "warning", gid, "root output", fmt::format("a root output names output {}, which the graph does not have", ro->childV("output")));
                    }
                }
            }
        }
    }

    SbsXml& root_;
    DesignerCatalogue* cat_;
    std::map<std::string, SbsNodeDef> own_;
    std::map<std::string, std::string> deps_;
};

} // namespace

json SbsProblem::toJson() const {
    json j{{"severity", severity}, {"where", where}, {"message", message}};
    if (!graph.empty()) {
        j["graph"] = graph;
    }
    return j;
}

std::vector<SbsProblem> checkSbs(const SbsXml& root, DesignerCatalogue* catalogue) {
    std::vector<SbsProblem> out;
    Checker(const_cast<SbsXml&>(root), catalogue).run(out);
    return out;
}

// ---- inspect ----------------------------------------------------------------------------------------------------------

Result<json> inspectSbs(const SbsXml& constRoot, const SbsInspectOptions& options, DesignerCatalogue* catalogue) {
    SbsXml& root = const_cast<SbsXml&>(constRoot);
    if (root.name != "package") {
        return fail("the file's root is <{}>, not <package>", root.name);
    }
    if (catalogue != nullptr && !catalogue->ensureLoaded()) {
        catalogue = nullptr;
    }
    json out;
    out["package"] = json{{"identifier", root.childV("identifier")}, {"formatVersion", root.childV("formatVersion")}};
    json deps = json::array();
    std::map<std::string, std::string> depFile;
    if (SbsXml* ds = root.child("dependencies")) {
        for (const SbsXml* d : ds->children("dependency")) {
            deps.push_back(json{{"uid", d->childV("uid")}, {"file", d->childV("filename")}});
            depFile[d->childV("uid")] = d->childV("filename");
        }
    }
    out["dependencies"] = deps;
    std::vector<SbsXml*> graphs = graphsOf(root);
    json gj = json::array();
    bool any = false;
    for (SbsXml* g : graphs) {
        const std::string gid = g->childV("identifier");
        if (!options.graph.empty() && gid != options.graph) {
            continue;
        }
        any = true;
        json one;
        one["id"] = gid;
        one["type"] = g->childV("graphtype");
        const SbsNodeDef iface = sbsGraphInterface(*g);
        if (!iface.label.empty() && iface.label != gid) {
            one["label"] = iface.label;
        }
        if (!iface.category.empty()) {
            one["category"] = iface.category;
        }
        json settings = json::array();
        for (const SbsSetting& s : iface.settings) {
            settings.push_back(s.toJson(false));
        }
        one["settings"] = settings;
        // image inputs with their input node
        std::map<std::string, std::string> entryNode;
        const std::vector<NodeInfo> nodes = nodesOf(*g);
        std::map<std::string, std::string> inputUidToId;
        if (const SbsXml* pis = g->child("paraminputs")) {
            for (const SbsXml* pi : pis->children("paraminput")) {
                inputUidToId[pi->childV("uid")] = pi->childV("identifier");
            }
        }
        for (const NodeInfo& n : nodes) {
            if (n.kind == Kind::Input) {
                entryNode[n.type] = n.uid;
            }
        }
        json imgs = json::array();
        if (const SbsXml* pis = g->child("paraminputs")) {
            for (const SbsXml* pi : pis->children("paraminput")) {
                const std::string t = pi->childV("type");
                if (t != "1" && t != "2") {
                    continue;
                }
                json ij{{"id", pi->childV("identifier")}, {"kind", t == "1" ? "color" : "grayscale"}};
                if (const auto it = entryNode.find(pi->childV("uid")); it != entryNode.end()) {
                    ij["node"] = it->second;
                }
                imgs.push_back(std::move(ij));
            }
        }
        one["imageInputs"] = imgs;
        // outputs with what feeds them
        std::map<std::string, std::string> outBridgeNode;
        std::map<std::string, std::string> outFeed;
        for (const NodeInfo& n : nodes) {
            if (n.kind == Kind::Output) {
                outBridgeNode[n.type] = n.uid;
                if (const SbsXml* cs = n.el->child("connections")) {
                    for (const SbsXml* c : cs->children("connection")) {
                        outFeed[n.type] = c->childV("connRef");
                    }
                }
            }
        }
        json outs = json::array();
        if (const SbsXml* gos = g->child("graphOutputs")) {
            for (const SbsXml* o : gos->children("graphoutput")) {
                json oj{{"id", o->childV("identifier")}};
                if (const SbsXml* us = o->child("usages")) {
                    json u = json::array();
                    for (const SbsXml* uu : us->children("usage")) {
                        u.push_back(uu->childV("name"));
                    }
                    if (!u.empty()) {
                        oj["usage"] = u.size() == 1 ? u[0] : u;
                    }
                }
                const std::string uid = o->childV("uid");
                if (const auto it = outBridgeNode.find(uid); it != outBridgeNode.end()) {
                    oj["node"] = it->second;
                }
                if (const auto it = outFeed.find(uid); it != outFeed.end()) {
                    oj["from"] = it->second;
                }
                outs.push_back(std::move(oj));
            }
        }
        one["outputs"] = outs;
        // nodes
        std::map<std::string, const NodeInfo*> byUid;
        for (const NodeInfo& n : nodes) {
            byUid[n.uid] = &n;
        }
        std::vector<json> nj;
        nj.reserve(nodes.size());
        for (const NodeInfo& n : nodes) {
            json nodeJ;
            nodeJ["id"] = n.uid;
            switch (n.kind) {
            case Kind::Filter:
                nodeJ["type"] = n.type;
                break;
            case Kind::Instance: {
                const auto [name, dep] = splitInstancePath(n.type);
                nodeJ["type"] = name;
                if (const auto it = depFile.find(dep); it != depFile.end() && it->second != "?himself") {
                    nodeJ["from"] = it->second;
                }
                break;
            }
            case Kind::Output:
                nodeJ["type"] = "output";
                if (const auto it = std::find_if(outs.begin(), outs.end(), [&](const json& o) { return o.value("node", "") == n.uid; });
                    it != outs.end()) {
                    nodeJ["output"] = it->at("id");
                }
                break;
            case Kind::Input:
                nodeJ["type"] = "input";
                if (const auto it = inputUidToId.find(n.type); it != inputUidToId.end()) {
                    nodeJ["input"] = it->second;
                }
                break;
            case Kind::Other:
                nodeJ["type"] = "other";
                break;
            }
            const std::vector<OutInfo> oi = outputsOfNode(n);
            if (n.kind == Kind::Instance || oi.size() > 1) {
                json o = json::object();
                for (std::size_t i = 0; i < oi.size(); ++i) {
                    o[oi[i].name.empty() ? std::to_string(i) : oi[i].name] = oi[i].uid;
                }
                nodeJ["out"] = o;
            } else if (oi.size() == 1) {
                nodeJ["out"] = oi[0].uid;
            }
            if (n.impl != nullptr) {
                if (const SbsXml* ps = n.impl->child("parameters"); ps != nullptr && !ps->kids.empty()) {
                    json pj = json::object();
                    for (const SbsXml* p : ps->children("parameter")) {
                        if (const SbsXml* pv = p->child("paramValue")) {
                            pj[p->childV("name")] = valueJson(*pv);
                        }
                    }
                    if (!pj.empty()) {
                        nodeJ["params"] = pj;
                    }
                }
            }
            if (const SbsXml* cs = n.el->child("connections"); cs != nullptr && !cs->kids.empty()) {
                json in = json::object();
                for (const SbsXml* c : cs->children("connection")) {
                    std::string from = c->childV("connRef");
                    const std::string ro = c->childV("connRefOutput");
                    if (!ro.empty()) {
                        const auto src = byUid.find(from);
                        if (src == byUid.end() || outputsOfNode(*src->second).size() != 1) {
                            from += "." + ro;
                        }
                    }
                    in[c->childV("identifier")] = from;
                }
                nodeJ["in"] = in;
            }
            nj.push_back(std::move(nodeJ));
        }
        one["nodeCount"] = nj.size();
        gj.push_back(std::move(one));
        // the nodes go in after the frame is built so the size can be held to the budget
        json& frame = gj.back();
        json nodeList = json::array();
        std::size_t used = frame.dump().size();
        const std::size_t first = std::min(options.nodeOffset, nj.size());
        std::size_t shown = 0;
        for (std::size_t i = first; i < nj.size(); ++i) {
            const std::size_t sz = nj[i].dump().size() + 1;
            if (used + sz > options.maxBytes && shown > 0) {
                break;
            }
            used += sz;
            nodeList.push_back(nj[i]);
            ++shown;
        }
        frame["nodes"] = nodeList;
        if (first + shown < nj.size()) {
            frame["nextNodeOffset"] = first + shown;
            frame["truncated"] = true;
        }
    }
    if (!any) {
        std::vector<std::string> ids;
        for (SbsXml* g : graphs) {
            ids.push_back(g->childV("identifier"));
        }
        return fail("the package has no graph '{}' (graphs: {})", options.graph, ids.empty() ? "none" : [&] {
            std::string s;
            for (const std::string& i : ids) {
                s += (s.empty() ? "" : ", ") + i;
            }
            return s;
        }());
    }
    out["graphs"] = gj;
    json problems = json::array();
    const std::vector<SbsProblem> ps = checkSbs(root, catalogue);
    for (std::size_t i = 0; i < ps.size() && i < 40; ++i) {
        if (options.graph.empty() || ps[i].graph == options.graph) {
            problems.push_back(ps[i].toJson());
        }
    }
    out["problems"] = problems;
    if (ps.size() > 40) {
        out["moreProblems"] = ps.size() - 40;
    }
    return out;
}

// ---- editing ----------------------------------------------------------------------------------------------------------

std::string newSbsPackage(const std::string& name) {
    std::size_t h = std::hash<std::string>{}(name);
    SbsXml root;
    root.name = "package";
    root.addV("identifier", name);
    root.addV("formatVersion", "1.1.0.202601");
    root.addV("updaterVersion", "1.1.0.202601");
    root.addV("fileUID", fmt::format("{{00000000-0000-0000-0000-{:012x}}}", h & 0xFFFFFFFFFFFFull));
    root.addV("versionUID", "0");
    root.add("dependencies");
    SbsXml& content = root.add("content");
    SbsXml& g = content.add("graph");
    g.addV("identifier", name);
    g.addV("uid", "1000");
    g.addV("graphtype", "material");
    g.add("paraminputs");
    g.add("graphOutputs");
    g.add("compNodes");
    g.add("baseParameters");
    g.add("root").add("rootOutputs");
    return writeSbsXml(root);
}

namespace {

constexpr const char* kGraphOrder[] = {"identifier", "uid",         "graphtype",  "attributes",     "options",
                                      "GUIlayoutComp", "paraminputs", "primaryInput", "graphOutputs", "compNodes",
                                      "baseParameters", "GUIObjects", "root"};

SbsXml& ensureGraphChild(SbsXml& graph, const std::string& name) {
    if (SbsXml* c = graph.child(name)) {
        return *c;
    }
    std::size_t rank = 0;
    for (std::size_t i = 0; i < std::size(kGraphOrder); ++i) {
        if (name == kGraphOrder[i]) {
            rank = i;
        }
    }
    std::size_t at = graph.kids.size();
    for (std::size_t k = 0; k < graph.kids.size(); ++k) {
        std::size_t r = std::size(kGraphOrder);
        for (std::size_t i = 0; i < std::size(kGraphOrder); ++i) {
            if (graph.kids[k]->name == kGraphOrder[i]) {
                r = i;
            }
        }
        if (r > rank) {
            at = k;
            break;
        }
    }
    auto fresh = std::make_unique<SbsXml>();
    fresh->name = name;
    SbsXml* p = fresh.get();
    graph.kids.insert(graph.kids.begin() + static_cast<std::ptrdiff_t>(at), std::move(fresh));
    return *p;
}

SbsXml& ensureConnections(SbsXml& node) {
    if (SbsXml* c = node.child("connections")) {
        return *c;
    }
    auto fresh = std::make_unique<SbsXml>();
    fresh->name = "connections";
    SbsXml* p = fresh.get();
    std::size_t at = 0;
    for (std::size_t i = 0; i < node.kids.size(); ++i) {
        if (node.kids[i]->name == "uid") {
            at = i + 1;
        }
    }
    node.kids.insert(node.kids.begin() + static_cast<std::ptrdiff_t>(at), std::move(fresh));
    return *p;
}

std::string numText(double d) {
    if (d == std::floor(d) && std::fabs(d) < 1e12) {
        return std::to_string(static_cast<long long>(d));
    }
    std::string s = fmt::format("{:.9g}", d);
    return s;
}

// A JSON value as the text of a constant of `type`, or the reason it does not fit.
Result<std::string> valueText(const json& v, const std::string& type, const std::string& what) {
    const int n = arityOf(type);
    if (type == "STRING") {
        if (!v.is_string()) {
            return fail("{} is a STRING: give text", what);
        }
        return v.get<std::string>();
    }
    if (type == "BOOLEAN") {
        if (v.is_boolean()) {
            return std::string(v.get<bool>() ? "1" : "0");
        }
        if (v.is_number_integer() && (v.get<int>() == 0 || v.get<int>() == 1)) {
            return std::to_string(v.get<int>());
        }
        return fail("{} is a BOOLEAN: give true or false", what);
    }
    const bool integer = type.rfind("INTEGER", 0) == 0;
    std::vector<double> nums;
    if (v.is_number()) {
        nums.push_back(v.get<double>());
    } else if (v.is_array()) {
        for (const json& e : v) {
            if (!e.is_number()) {
                return fail("{} is {}: give {} number(s)", what, type, n);
            }
            nums.push_back(e.get<double>());
        }
    } else {
        return fail("{} is {}: give {}", what, type, n == 1 ? "a number" : fmt::format("a list of {} numbers", n));
    }
    if (static_cast<int>(nums.size()) != n) {
        return fail("{} is {}: it takes {} number(s), not {}", what, type, n, nums.size());
    }
    std::string text;
    for (std::size_t i = 0; i < nums.size(); ++i) {
        if (!std::isfinite(nums[i])) {
            return fail("{} must be finite numbers", what);
        }
        if (integer && nums[i] != std::floor(nums[i])) {
            return fail("{} is {}: give whole numbers", what, type);
        }
        text += (i ? " " : "") + numText(nums[i]);
    }
    return text;
}

class Editor {
public:
    Editor(SbsXml& root, SbsXml& graph, DesignerCatalogue* cat) : root_(root), graph_(graph), cat_(cat), check_(root, cat) {
        std::int64_t maxUid = 1000;
        std::vector<const SbsXml*> stack{&root};
        while (!stack.empty()) {
            const SbsXml* e = stack.back();
            stack.pop_back();
            if (e->name == "uid" || e->name == "rootnode") {
                char* end = nullptr;
                const long long u = std::strtoll(e->v().c_str(), &end, 10);
                if (end != nullptr && *end == '\0') {
                    maxUid = std::max<std::int64_t>(maxUid, u);
                }
            }
            for (const auto& k : e->kids) {
                stack.push_back(k.get());
            }
        }
        next_ = maxUid + 1;
        double x = 0;
        for (const NodeInfo& n : nodesOf(graph_)) {
            if (const SbsXml* l = n.el->child("GUILayout")) {
                const auto parts = splitSpaces(l->childV("gpos"));
                if (!parts.empty()) {
                    x = std::max(x, std::atof(parts[0].c_str()));
                }
            }
        }
        x_ = x + 160;
    }

    json applied = json::array();
    json created = json::array();

    Result<void> apply(const json& op) {
        if (!op.is_object() || !op.contains("op") || !op.at("op").is_string()) {
            return fail("each edit is an object with an \"op\"");
        }
        const std::string kind = op.at("op").get<std::string>();
        static const std::vector<std::string> known{"set_param", "set_default", "add_node",    "remove_node", "connect",
                                                    "disconnect", "expose_input", "expose_output", "bind_param", "remove_output"};
        if (std::find(known.begin(), known.end(), kind) == known.end()) {
            return fail("unknown edit '{}' (edits: set_param, set_default, add_node, remove_node, connect, disconnect, "
                        "expose_input, expose_output, bind_param, remove_output)",
                        kind);
        }
        const auto allowed = [&](std::initializer_list<const char*> keys) -> Result<void> {
            for (auto it = op.begin(); it != op.end(); ++it) {
                if (it.key() == "op") {
                    continue;
                }
                if (std::none_of(keys.begin(), keys.end(), [&](const char* k) { return it.key() == k; })) {
                    std::string l;
                    for (const char* k : keys) {
                        l += (l.empty() ? "" : ", ") + std::string(k);
                    }
                    return fail("{} takes no '{}' (it takes {})", kind, it.key(), l);
                }
            }
            return {};
        };
        if (kind == "set_param") {
            if (auto r = allowed({"node", "name", "value"}); !r) return r;
            return setParam(op);
        }
        if (kind == "set_default") {
            if (auto r = allowed({"setting", "value"}); !r) return r;
            return setDefault(op);
        }
        if (kind == "add_node") {
            if (auto r = allowed({"type", "library", "package", "as", "params", "inputs"}); !r) return r;
            return addNode(op);
        }
        if (kind == "remove_node") {
            if (auto r = allowed({"node"}); !r) return r;
            return removeNode(op);
        }
        if (kind == "connect") {
            if (auto r = allowed({"node", "input", "from"}); !r) return r;
            return connect(op);
        }
        if (kind == "disconnect") {
            if (auto r = allowed({"node", "input"}); !r) return r;
            return disconnect(op);
        }
        if (kind == "expose_input") {
            if (auto r = allowed({"id", "type", "default", "min", "max", "group", "as"}); !r) return r;
            return exposeInput(op);
        }
        if (kind == "expose_output") {
            if (auto r = allowed({"id", "from", "usage"}); !r) return r;
            return exposeOutput(op);
        }
        if (kind == "remove_output") {
            if (auto r = allowed({"id"}); !r) return r;
            return removeOutput(op);
        }
        if (auto r = allowed({"node", "name", "setting"}); !r) return r;
        return bindParam(op);
    }

private:
    std::string newUid() { return std::to_string(next_++); }

    Result<std::string> str(const json& op, const char* key) const {
        if (!op.contains(key) || !op.at(key).is_string() || op.at(key).get<std::string>().empty()) {
            return fail("{} needs \"{}\" (text)", op.value("op", std::string{}), key);
        }
        return op.at(key).get<std::string>();
    }

    // a node by alias or id
    Result<NodeInfo> node(const std::string& ref) {
        std::string id = ref;
        if (const auto a = alias_.find(ref); a != alias_.end()) {
            id = a->second;
        }
        const std::vector<NodeInfo> ns = nodesOf(graph_);
        for (const NodeInfo& n : ns) {
            if (n.uid == id) {
                return n;
            }
        }
        std::string ids;
        for (std::size_t i = 0; i < ns.size() && i < 12; ++i) {
            ids += (i ? ", " : "") + ns[i].uid;
        }
        return fail("there is no node '{}' in graph '{}' (nodes: {}{})", ref, graph_.childV("identifier"), ids, ns.size() > 12 ? ", ..." : "");
    }

    // The definition and the settings of a node.
    const SbsNodeDef* defOf(const NodeInfo& n) const {
        if (n.kind == Kind::Filter) {
            return check_.filterDef(n.type);
        }
        if (n.kind == Kind::Instance) {
            if (const auto it = nodeDef_.find(n.uid); it != nodeDef_.end()) {
                return it->second;
            }
            return check_.instanceDef(n.type);
        }
        return nullptr;
    }

    SbsXml* paramsOf(const NodeInfo& n) const {
        SbsXml* ps = n.impl->child("parameters");
        if (ps == nullptr) {
            ps = &n.impl->add("parameters");
        }
        return ps;
    }

    void putParam(const NodeInfo& n, const std::string& name, const std::string& tag, const std::string& value) {
        SbsXml* ps = paramsOf(n);
        for (auto& k : ps->kids) {
            if (k->name == "parameter" && k->childV("name") == name) {
                ps->eraseKid(k.get());
                break;
            }
        }
        // keep a replaced parameter's place at the end: order of parameters carries no meaning
        SbsXml& p = ps->add("parameter");
        p.addV("name", name);
        p.addV("relativeTo", "0");
        p.add("paramValue").addV(tag, value);
    }

    Result<void> setParam(const json& op) {
        auto nodeRef = str(op, "node");
        auto name = str(op, "name");
        if (!nodeRef) return std::unexpected(nodeRef.error());
        if (!name) return std::unexpected(name.error());
        if (!op.contains("value")) {
            return fail("set_param needs \"value\"");
        }
        auto n = node(*nodeRef);
        if (!n) return std::unexpected(n.error());
        if (n->kind != Kind::Filter && n->kind != Kind::Instance) {
            return fail("node {} is an input or output node: it has no settings", n->uid);
        }
        const SbsNodeDef* def = defOf(*n);
        const SbsSetting* st = def != nullptr ? def->setting(*name) : nullptr;
        if (st == nullptr && def != nullptr) st = commonSetting(*name);
        if (def == nullptr) {
            return fail("node {} ({}) is not a node this tool knows the settings of", n->uid, n->type);
        }
        if (st == nullptr) {
            std::string names;
            for (const SbsSetting& s : def->settings) {
                names += (names.empty() ? "" : ", ") + s.id;
            }
            return fail("node {} ({}) has no setting '{}' (it has: {})", n->uid, def->name, *name, names);
        }
        auto text = valueText(op.at("value"), st->type, fmt::format("'{}'", *name));
        if (!text) return std::unexpected(text.error());
        putParam(*n, *name, valueTag(st->type), *text);
        applied.push_back(fmt::format("set {}.{} = {}", n->uid, *name, *text));
        return {};
    }

    Result<void> bindParam(const json& op) {
        auto nodeRef = str(op, "node");
        auto name = str(op, "name");
        auto setting = str(op, "setting");
        if (!nodeRef) return std::unexpected(nodeRef.error());
        if (!name) return std::unexpected(name.error());
        if (!setting) return std::unexpected(setting.error());
        auto n = node(*nodeRef);
        if (!n) return std::unexpected(n.error());
        return bind(*n, *name, *setting);
    }

    Result<void> bind(const NodeInfo& n, const std::string& name, const std::string& setting) {
        if (n.kind != Kind::Filter && n.kind != Kind::Instance) {
            return fail("node {} has no settings", n.uid);
        }
        const SbsNodeDef* def = defOf(n);
        const SbsSetting* st = def != nullptr ? def->setting(name) : nullptr;
        if (st == nullptr && def != nullptr) st = commonSetting(name);
        if (st == nullptr) {
            return fail("node {} has no setting '{}'", n.uid, name);
        }
        const SbsNodeDef graphIface = sbsGraphInterface(graph_);
        const SbsSetting* gs = graphIface.setting(setting);
        if (gs == nullptr) {
            return fail("the graph has no exposed setting '{}': expose_input it first", setting);
        }
        if (gs->type != st->type) {
            return fail("'{}' is {} but the setting '{}' is {}", name, st->type, setting, gs->type);
        }
        std::string fn;
        std::string typeCode;
        if (st->type == "BOOLEAN") {
            fn = "get_bool";
            typeCode = "4";
        } else if (st->type.rfind("FLOAT", 0) == 0) {
            fn = "get_float" + st->type.substr(5);
            typeCode = std::to_string(256 << (st->type[5] - '1'));
        } else if (st->type.rfind("INTEGER", 0) == 0) {
            fn = "get_integer" + st->type.substr(7);
            static const char* codes[] = {"16", "32", "64", "128"};
            typeCode = codes[st->type[7] - '1'];
        } else {
            return fail("a {} setting cannot be bound", st->type);
        }
        SbsXml* ps = paramsOf(n);
        for (auto& k : ps->kids) {
            if (k->name == "parameter" && k->childV("name") == name) {
                ps->eraseKid(k.get());
                break;
            }
        }
        SbsXml& p = ps->add("parameter");
        p.addV("name", name);
        p.addV("relativeTo", "0");
        SbsXml& dv = p.add("paramValue").add("dynamicValue");
        const std::string u = newUid();
        dv.addV("rootnode", u);
        SbsXml& pn = dv.add("paramNodes").add("paramNode");
        pn.addV("uid", u);
        pn.add("GUILayout").addV("gpos", "0 0 0");
        pn.addV("function", fn);
        pn.addV("type", typeCode);
        SbsXml& fd = pn.add("funcDatas").add("funcData");
        fd.addV("name", fn);
        fd.add("constantValue").addV("constantValueString", setting);
        applied.push_back(fmt::format("bound {}.{} to the setting '{}'", n.uid, name, setting));
        return {};
    }

    Result<void> setDefault(const json& op) {
        auto id = str(op, "setting");
        if (!id) return std::unexpected(id.error());
        if (!op.contains("value")) {
            return fail("set_default needs \"value\"");
        }
        SbsXml* pis = graph_.child("paraminputs");
        if (pis != nullptr) {
            for (SbsXml* pi : pis->children("paraminput")) {
                if (pi->childV("identifier") != *id) {
                    continue;
                }
                const std::string code = pi->childV("type");
                if (code == "1" || code == "2") {
                    return fail("'{}' is an image input: it has no default value to set", *id);
                }
                const SbsNodeDef iface = sbsGraphInterface(graph_);
                const SbsSetting* st = iface.setting(*id);
                auto text = valueText(op.at("value"), st != nullptr ? st->type : "FLOAT1", fmt::format("'{}'", *id));
                if (!text) return std::unexpected(text.error());
                SbsXml* dv = pi->child("defaultValue");
                if (dv == nullptr || dv->kids.empty()) {
                    return fail("'{}' has no default value to replace", *id);
                }
                dv->kids[0]->attrs.clear();
                dv->kids[0]->attrs.emplace_back("v", *text);
                applied.push_back(fmt::format("default of '{}' = {}", *id, *text));
                return {};
            }
        }
        return fail("the graph has no exposed setting '{}'", *id);
    }

    // "node" or "node.output" (output by identifier or id)
    struct Source {
        std::string node;
        std::string output; // uid
        std::string comptype;
    };
    Result<Source> source(const std::string& ref) {
        std::string nodePart = ref;
        std::string outPart;
        if (const std::size_t dot = ref.find('.'); dot != std::string::npos) {
            nodePart = ref.substr(0, dot);
            outPart = ref.substr(dot + 1);
        }
        auto n = node(nodePart);
        if (!n) return std::unexpected(n.error());
        if (n->kind == Kind::Output) {
            return fail("node {} is an output node: it has no output to read", n->uid);
        }
        const std::vector<OutInfo> outs = outputsOfNode(*n);
        if (outs.empty()) {
            return fail("node {} has no output", n->uid);
        }
        const OutInfo* chosen = nullptr;
        if (outPart.empty()) {
            const OutInfo* main = nullptr;
            int mains = 0;
            for (const OutInfo& o : outs) {
                if (o.name == "output") {
                    main = &o;
                    ++mains;
                }
            }
            if (outs.size() > 1 && mains == 1) {
                chosen = main; // Designer's main output
            } else if (outs.size() > 1) {
                std::string l;
                for (const OutInfo& o : outs) {
                    l += (l.empty() ? "" : ", ") + (o.name.empty() ? o.uid : o.name);
                }
                return fail("node {} has {} outputs ({}): write it as node.output", n->uid, outs.size(), l);
            } else {
                chosen = &outs[0];
            }
        } else {
            for (const OutInfo& o : outs) {
                if (o.uid == outPart || (!o.name.empty() && o.name == outPart)) {
                    chosen = &o;
                }
            }
            if (chosen == nullptr) {
                std::string l;
                for (const OutInfo& o : outs) {
                    l += (l.empty() ? "" : ", ") + (o.name.empty() ? o.uid : o.name);
                }
                return fail("node {} has no output '{}' (outputs: {})", n->uid, outPart, l);
            }
        }
        return Source{n->uid, chosen->uid, chosen->comptype};
    }

    Result<void> wire(const NodeInfo& dest, const std::string& input, const std::string& from) {
        const SbsNodeDef* def = defOf(dest);
        if (dest.kind == Kind::Input) {
            return fail("node {} is an input node: nothing feeds it", dest.uid);
        }
        if (dest.kind == Kind::Output) {
            if (input != "inputNodeOutput") {
                return fail("an output node's only input is 'inputNodeOutput'");
            }
        } else if (def == nullptr) {
            return fail("node {} ({}) is not a node this tool knows the inputs of", dest.uid, dest.type);
        } else if (def->input(input) == nullptr && input.rfind('#', 0) != 0) {
            const SbsSetting* st = def->setting(input);
            if (st != nullptr && !st->connectable) {
                return fail("'{}' of node {} is a setting, not an image input: use set_param (or bind_param to a setting)", input, dest.uid);
            }
            if (st == nullptr) {
                std::string l;
                for (const SbsPort& p : def->inputs) {
                    l += (l.empty() ? "" : ", ") + p.id;
                }
                return fail("node {} ({}) has no input '{}' (inputs: {})", dest.uid, def->name, input, l.empty() ? "none" : l);
            }
        }
        auto src = source(from);
        if (!src) return std::unexpected(src.error());
        if (src->node == dest.uid) {
            return fail("a node cannot read its own output");
        }
        const bool image = isImageType(src->comptype);
        const bool wantsValue = dest.kind == Kind::Instance && def != nullptr && def->input(input) == nullptr;
        if (!image && !wantsValue) {
            return fail("input '{}' of node {} wants an image, but node {} makes a value", input, dest.uid, src->node);
        }
        if (image && wantsValue) {
            return fail("input '{}' of node {} wants a value, but node {} makes an image", input, dest.uid, src->node);
        }
        SbsXml& cs = ensureConnections(*dest.el);
        for (auto& k : cs.kids) {
            if (k->name == "connection" && k->childV("identifier") == input) {
                cs.eraseKid(k.get());
                break;
            }
        }
        SbsXml& c = cs.add("connection");
        c.addV("identifier", input);
        c.addV("connRef", src->node);
        c.addV("connRefOutput", src->output);
        return {};
    }

    Result<void> connect(const json& op) {
        auto nodeRef = str(op, "node");
        auto input = str(op, "input");
        auto from = str(op, "from");
        if (!nodeRef) return std::unexpected(nodeRef.error());
        if (!input) return std::unexpected(input.error());
        if (!from) return std::unexpected(from.error());
        auto n = node(*nodeRef);
        if (!n) return std::unexpected(n.error());
        if (auto r = wire(*n, *input, *from); !r) return r;
        applied.push_back(fmt::format("connected {}.{} <- {}", n->uid, *input, *from));
        return {};
    }

    Result<void> disconnect(const json& op) {
        auto nodeRef = str(op, "node");
        auto input = str(op, "input");
        if (!nodeRef) return std::unexpected(nodeRef.error());
        if (!input) return std::unexpected(input.error());
        auto n = node(*nodeRef);
        if (!n) return std::unexpected(n.error());
        SbsXml* cs = n->el->child("connections");
        if (cs != nullptr) {
            for (auto& k : cs->kids) {
                if (k->name == "connection" && k->childV("identifier") == *input) {
                    cs->eraseKid(k.get());
                    if (cs->kids.empty()) {
                        n->el->eraseKid(cs);
                    }
                    applied.push_back(fmt::format("disconnected {}.{}", n->uid, *input));
                    return {};
                }
            }
        }
        return fail("input '{}' of node {} is not connected", *input, n->uid);
    }

    Result<void> removeNode(const json& op) {
        auto nodeRef = str(op, "node");
        if (!nodeRef) return std::unexpected(nodeRef.error());
        auto n = node(*nodeRef);
        if (!n) return std::unexpected(n.error());
        if (n->kind == Kind::Input || n->kind == Kind::Output) {
            return fail("node {} is the graph's {} node: it goes with the exposed {}, which {} removes", n->uid,
                        n->kind == Kind::Input ? "input" : "output", n->kind == Kind::Input ? "input" : "output",
                        n->kind == Kind::Input ? "this tool does not" : "remove_output");
        }
        for (const NodeInfo& o : nodesOf(graph_)) {
            if (const SbsXml* cs = o.el->child("connections")) {
                for (const SbsXml* c : cs->children("connection")) {
                    if (c->childV("connRef") == n->uid) {
                        return fail("node {} still reads node {} (input '{}'): rewire or disconnect it first", o.uid, n->uid,
                                    c->childV("identifier"));
                    }
                }
            }
        }
        graph_.child("compNodes")->eraseKid(n->el);
        applied.push_back(fmt::format("removed node {}", n->uid));
        return {};
    }

    // An exposed output goes with its output node and its root entry.
    Result<void> removeOutput(const json& op) {
        auto id = str(op, "id");
        if (!id) return std::unexpected(id.error());
        SbsXml* gos = graph_.child("graphOutputs");
        SbsXml* go = nullptr;
        std::string names;
        if (gos != nullptr) {
            for (auto& k : gos->kids) {
                if (k->name == "graphoutput") {
                    names += (names.empty() ? "" : ", ") + k->childV("identifier");
                    if (k->childV("identifier") == *id) {
                        go = k.get();
                    }
                }
            }
        }
        if (go == nullptr) {
            return fail("the graph has no output '{}' (outputs: {})", *id, names.empty() ? "none" : names);
        }
        const std::string uid = go->childV("uid");
        SbsXml* cn = graph_.child("compNodes");
        std::vector<SbsXml*> bridges;
        for (auto& k : cn->kids) {
            if (k->name != "compNode") continue;
            const SbsXml* impl = k->child("compImplementation");
            const SbsXml* br = impl != nullptr ? impl->child("compOutputBridge") : nullptr;
            if (br != nullptr && br->childV("output") == uid) {
                bridges.push_back(k.get());
            }
        }
        for (SbsXml* b : bridges) {
            cn->eraseKid(b);
        }
        if (SbsXml* root = graph_.child("root")) {
            if (SbsXml* ros = root->child("rootOutputs")) {
                std::vector<SbsXml*> gone;
                for (auto& k : ros->kids) {
                    if (k->name == "rootOutput" && k->childV("output") == uid) {
                        gone.push_back(k.get());
                    }
                }
                for (SbsXml* g : gone) {
                    ros->eraseKid(g);
                }
            }
        }
        gos->eraseKid(go);
        applied.push_back(fmt::format("removed output '{}'", *id));
        return {};
    }

    std::string ensureDependency(const std::string& package) {
        const std::string file = "sbs://" + package + ".sbs";
        SbsXml* deps = root_.child("dependencies");
        if (deps == nullptr) {
            // after versionUID, before content
            auto fresh = std::make_unique<SbsXml>();
            fresh->name = "dependencies";
            deps = fresh.get();
            std::size_t at = root_.kids.size();
            for (std::size_t i = 0; i < root_.kids.size(); ++i) {
                if (root_.kids[i]->name == "content") {
                    at = i;
                    break;
                }
            }
            root_.kids.insert(root_.kids.begin() + static_cast<std::ptrdiff_t>(at), std::move(fresh));
        }
        for (const SbsXml* d : deps->children("dependency")) {
            if (d->childV("filename") == file) {
                return d->childV("uid");
            }
        }
        const std::string uid = newUid();
        SbsXml& d = deps->add("dependency");
        d.addV("filename", file);
        d.addV("uid", uid);
        d.addV("type", "package");
        d.addV("fileUID", "0");
        d.addV("versionUID", "0");
        return uid;
    }

    Result<void> addNode(const json& op) {
        const bool lib = op.contains("library");
        if (lib == op.contains("type")) {
            return fail("add_node takes \"type\" (an atomic node such as blend) or \"library\" (a library graph such as "
                        "clouds_2), one of them");
        }
        if (cat_ == nullptr) {
            return fail("Designer's node catalogue is not available");
        }
        SbsXml& cn = *graph_.child("compNodes");
        const SbsNodeDef* def = nullptr;
        std::string alias = op.value("as", std::string{});
        if (!alias.empty() && alias_.count(alias) != 0) {
            return fail("the name '{}' is used twice", alias);
        }
        if (lib) {
            if (!op.at("library").is_string()) {
                return fail("\"library\" is the graph's name");
            }
            const std::string name = op.at("library").get<std::string>();
            const std::string package = op.value("package", std::string{});
            if (!package.empty()) {
                def = cat_->library(package, name);
            } else {
                const auto many = cat_->libraryByName(name);
                if (many.size() > 1) {
                    std::string l;
                    for (const SbsNodeDef* d : many) {
                        l += (l.empty() ? "" : ", ") + d->package;
                    }
                    return fail("'{}' is in several packages ({}): add \"package\"", name, l);
                }
                def = many.empty() ? nullptr : many[0];
            }
            if (def == nullptr) {
                return fail("there is no library graph '{}': search designer.node_catalogue for the name", name);
            }
        } else {
            if (!op.at("type").is_string()) {
                return fail("\"type\" is the node's name");
            }
            const std::string name = op.at("type").get<std::string>();
            def = cat_->atomic(name);
            if (def == nullptr) {
                return fail("'{}' is not an atomic node (search designer.node_catalogue with kind atomic)", name);
            }
            if (!def->note.empty()) {
                return fail("'{}' cannot be added here: it {}", name, def->note);
            }
        }
        const std::string uid = newUid();
        SbsXml& n = cn.add("compNode");
        n.addV("uid", uid);
        n.add("GUILayout").addV("gpos", fmt::format("{} {} 0", numText(x_), numText(y_)));
        SbsXml& outs = n.add("compOutputs");
        SbsXml& ci = n.add("compImplementation");
        json made = json::object();
        if (lib) {
            const std::string dep = ensureDependency(def->package);
            SbsXml& inst = ci.add("compInstance");
            inst.addV("path", fmt::format("pkg:///{}?dependency={}", def->name, dep));
            inst.add("parameters");
            SbsXml& bridges = inst.add("outputBridgings");
            for (const SbsPort& o : def->outputs) {
                const std::string ou = newUid();
                SbsXml& co = outs.add("compOutput");
                co.addV("uid", ou);
                co.addV("comptype", "2");
                SbsXml& b = bridges.add("outputBridging");
                b.addV("uid", ou);
                b.addV("identifier", o.id);
                made[o.id] = ou;
            }
        } else {
            SbsXml& f = ci.add("compFilter");
            f.addV("filter", def->name);
            f.add("parameters");
            const std::string ou = newUid();
            SbsXml& co = outs.add("compOutput");
            co.addV("uid", ou);
            co.addV("comptype", def->name == "uniform" ? "1" : "2");
            made["output"] = ou;
        }
        // reread so the new node is a NodeInfo
        NodeInfo ni = nodeInfo(n);
        nodeDef_[uid] = def;
        if (!alias.empty()) {
            alias_[alias] = uid;
        }
        if (op.contains("params")) {
            if (!op.at("params").is_object()) {
                return fail("\"params\" is an object of setting names and values");
            }
            for (auto it = op.at("params").begin(); it != op.at("params").end(); ++it) {
                json sp{{"op", "set_param"}, {"node", uid}, {"name", it.key()}, {"value", it.value()}};
                if (auto r = setParam(sp); !r) return r;
                applied.erase(applied.size() - 1);
            }
        }
        bool colorSource = false;
        if (op.contains("inputs")) {
            if (!op.at("inputs").is_object()) {
                return fail("\"inputs\" is an object of input names and sources (\"destination\": \"1200\")");
            }
            for (auto it = op.at("inputs").begin(); it != op.at("inputs").end(); ++it) {
                if (!it.value().is_string()) {
                    return fail("input '{}' needs a source: a node id, or node.output", it.key());
                }
                if (auto r = wire(ni, it.key(), it.value().get<std::string>()); !r) return r;
                if (auto s = source(it.value().get<std::string>()); s && s->comptype == "1") {
                    colorSource = true;
                }
            }
        }
        // A node that is fed a colour image makes one (except where it was told not to)
        if (!lib && colorSource) {
            bool gray = false;
            if (const SbsXml* ps = ni.impl->child("parameters")) {
                for (const SbsXml* p : ps->children("parameter")) {
                    if (p->childV("name") == "colorswitch" && p->child("paramValue") != nullptr &&
                        !p->child("paramValue")->kids.empty() && p->child("paramValue")->kids[0]->v() == "0") {
                        gray = true;
                    }
                }
            }
            if (!gray) {
                n.child("compOutputs")->kids[0]->setV("comptype", "1");
            }
        }
        if (!lib && def->name == "uniform") {
            if (const SbsXml* ps = ni.impl->child("parameters")) {
                for (const SbsXml* p : ps->children("parameter")) {
                    if (p->childV("name") == "colorswitch" && p->child("paramValue") != nullptr && !p->child("paramValue")->kids.empty() &&
                        p->child("paramValue")->kids[0]->v() == "0") {
                        n.child("compOutputs")->kids[0]->setV("comptype", "2");
                    }
                }
            }
        }
        json c{{"id", uid}, {"outputs", made}};
        if (!alias.empty()) {
            c["as"] = alias;
        }
        created.push_back(c);
        applied.push_back(fmt::format("added {} node {}{}", def->name, uid, alias.empty() ? "" : " (" + alias + ")"));
        return {};
    }

    Result<void> exposeInput(const json& op) {
        auto id = str(op, "id");
        auto type = str(op, "type");
        if (!id) return std::unexpected(id.error());
        if (!type) return std::unexpected(type.error());
        const std::string t = *type;
        SbsXml& pis = ensureGraphChild(graph_, "paraminputs");
        for (const SbsXml* pi : pis.children("paraminput")) {
            if (pi->childV("identifier") == *id) {
                return fail("the graph already has an input called '{}'", *id);
            }
        }
        if (id->find_first_of(" \t\"<>&") != std::string::npos) {
            return fail("an input's id is plain text without spaces or quotes");
        }
        const std::string uid = newUid();
        SbsXml& pi = pis.add("paraminput");
        pi.addV("identifier", *id);
        pi.addV("uid", uid);
        if (t == "image" || t == "image_color" || t == "image_gray") {
            const bool color = t != "image_gray";
            pi.addV("isConnectable", "1");
            pi.addV("type", color ? "1" : "2");
            pi.add("defaultValue").addV(color ? "constantValueFloat4" : "constantValueFloat1", color ? "0 0 0 1" : "0");
            SbsXml& w = pi.add("defaultWidget");
            w.addV("name", "");
            w.add("options");
            // its input node
            SbsXml& cn = *graph_.child("compNodes");
            const std::string nu = newUid();
            const std::string ou = newUid();
            SbsXml& n = cn.add("compNode");
            n.addV("uid", nu);
            n.add("GUILayout").addV("gpos", fmt::format("{} {} 0", numText(x_), numText(y_ += 150)));
            SbsXml& co = n.add("compOutputs").add("compOutput");
            co.addV("uid", ou);
            co.addV("comptype", color ? "1" : "2");
            SbsXml& ib = n.add("compImplementation").add("compInputBridge");
            ib.addV("entry", uid);
            ib.add("parameters");
            const std::string alias = op.value("as", std::string{});
            if (!alias.empty()) {
                alias_[alias] = nu;
            }
            json c{{"id", nu}, {"outputs", json{{"output", ou}}}, {"input", *id}};
            if (!alias.empty()) {
                c["as"] = alias;
            }
            created.push_back(c);
            applied.push_back(fmt::format("exposed image input '{}' as node {}", *id, nu));
            return {};
        }
        static const std::map<std::string, std::pair<std::string, std::string>> kinds{
            {"float", {"256", "FLOAT1"}},     {"float2", {"512", "FLOAT2"}},     {"float3", {"1024", "FLOAT3"}},
            {"float4", {"2048", "FLOAT4"}},   {"int", {"16", "INTEGER1"}},       {"int2", {"32", "INTEGER2"}},
            {"int3", {"64", "INTEGER3"}},     {"int4", {"128", "INTEGER4"}},     {"bool", {"4", "BOOLEAN"}}};
        const auto k = kinds.find(t);
        if (k == kinds.end()) {
            return fail("an input's type is float, float2, float3, float4, int, int2, int3, int4, bool, image_color or image_gray");
        }
        const std::string& code = k->second.first;
        const std::string& stype = k->second.second;
        std::string def;
        if (op.contains("default")) {
            auto text = valueText(op.at("default"), stype, "the default");
            if (!text) {
                pis.eraseKid(&pi);
                return std::unexpected(text.error());
            }
            def = *text;
        } else {
            for (int i = 0; i < arityOf(stype); ++i) {
                def += (i ? " 0" : "0");
            }
        }
        pi.addV("type", code);
        const char* dtag = stype == "FLOAT1"      ? "constantValueFloat1"
                           : stype == "FLOAT2"    ? "constantValueFloat2"
                           : stype == "FLOAT3"    ? "constantValueFloat3"
                           : stype == "FLOAT4"    ? "constantValueFloat4"
                           : stype == "INTEGER1"  ? "constantValueInt1"
                           : stype == "INTEGER2"  ? "constantValueInt2"
                           : stype == "INTEGER3"  ? "constantValueInt3"
                           : stype == "INTEGER4"  ? "constantValueInt4"
                                                  : "constantValueBool";
        pi.add("defaultValue").addV(dtag, def);
        SbsXml& w = pi.add("defaultWidget");
        const bool slider = stype == "FLOAT1" || stype == "INTEGER1";
        w.addV("name", slider ? "slider" : (stype == "FLOAT4" || stype == "FLOAT3") ? "color" : stype == "BOOLEAN" ? "togglebutton" : "");
        SbsXml& opts = w.add("options");
        if (slider) {
            const auto lim = [&](const char* key, const char* fallback) {
                return op.contains(key) && op.at(key).is_number() ? numText(op.at(key).get<double>()) : std::string(fallback);
            };
            const auto addOpt = [&](const char* n, const std::string& v) {
                SbsXml& o = opts.add("option");
                o.addV("name", n);
                o.addV("value", v);
            };
            addOpt("min", lim("min", "0"));
            addOpt("max", lim("max", stype == "FLOAT1" ? "1" : "16"));
            if (stype == "INTEGER1") {
                addOpt("step", "1");
            }
        }
        if (op.contains("group") && op.at("group").is_string()) {
            pi.addV("group", op.at("group").get<std::string>());
        }
        applied.push_back(fmt::format("exposed setting '{}' ({}, default {})", *id, stype, def));
        return {};
    }

    Result<void> exposeOutput(const json& op) {
        auto id = str(op, "id");
        auto from = str(op, "from");
        if (!id) return std::unexpected(id.error());
        if (!from) return std::unexpected(from.error());
        if (id->find_first_of(" \t\"<>&") != std::string::npos) {
            return fail("an output's id is plain text without spaces or quotes");
        }
        SbsXml& gos = ensureGraphChild(graph_, "graphOutputs");
        for (const SbsXml* o : gos.children("graphoutput")) {
            if (o->childV("identifier") == *id) {
                return fail("the graph already has an output called '{}'", *id);
            }
        }
        auto src = source(*from);
        if (!src) return std::unexpected(src.error());
        if (!isImageType(src->comptype)) {
            return fail("an output must be an image: node {} makes a value", src->node);
        }
        const std::string uid = newUid();
        SbsXml& go = gos.add("graphoutput");
        go.addV("identifier", *id);
        go.addV("uid", uid);
        if (op.contains("usage")) {
            if (!op.at("usage").is_string()) {
                gos.eraseKid(&go);
                return fail("\"usage\" is a name such as baseColor, normal, roughness, metallic, height, ambientOcclusion, "
                            "emissive or opacity");
            }
            SbsXml& u = go.add("usages").add("usage");
            u.addV("components", "RGBA");
            u.addV("name", op.at("usage").get<std::string>());
        }
        SbsXml& cn = *graph_.child("compNodes");
        const std::string nu = newUid();
        SbsXml& n = cn.add("compNode");
        n.addV("uid", nu);
        SbsXml& c = n.add("connections").add("connection");
        c.addV("identifier", "inputNodeOutput");
        c.addV("connRef", src->node);
        c.addV("connRefOutput", src->output);
        n.add("GUILayout").addV("gpos", fmt::format("{} {} 0", numText(x_ + 160), numText(y_)));
        n.add("compImplementation").add("compOutputBridge").addV("output", uid);
        SbsXml& ros = ensureGraphChild(graph_, "root");
        SbsXml* rootOutputs = ros.child("rootOutputs");
        if (rootOutputs == nullptr) {
            rootOutputs = &ros.add("rootOutputs");
        }
        SbsXml& ro = rootOutputs->add("rootOutput");
        ro.addV("output", uid);
        ro.addV("format", "0");
        ro.addV("usertag", "");
        json cj{{"id", nu}, {"output", *id}};
        created.push_back(cj);
        applied.push_back(fmt::format("exposed output '{}' from {}", *id, *from));
        return {};
    }

    SbsXml& root_;
    SbsXml& graph_;
    DesignerCatalogue* cat_;
    Checker check_;
    std::int64_t next_ = 1001;
    double x_ = 0;
    double y_ = 0;
    std::map<std::string, std::string> alias_;
    std::map<std::string, const SbsNodeDef*> nodeDef_; // an instance added in this call: its definition
};

} // namespace

Result<SbsEditResult> editSbs(SbsXml& root, const std::string& graph, const json& ops, DesignerCatalogue* catalogue) {
    if (root.name != "package") {
        return fail("the file's root is <{}>, not <package>", root.name);
    }
    if (!ops.is_array() || ops.empty()) {
        return fail("give \"edits\": a list of edits (set_param, set_default, add_node, remove_node, connect, disconnect, "
                    "expose_input, expose_output, bind_param, remove_output)");
    }
    if (ops.size() > 200) {
        return fail("at most 200 edits in a call");
    }
    if (catalogue != nullptr) {
        if (auto ok = catalogue->ensureLoaded(); !ok) {
            catalogue = nullptr;
        }
    }
    std::vector<SbsXml*> graphs = graphsOf(root);
    SbsXml* target = nullptr;
    if (graph.empty()) {
        if (graphs.size() != 1) {
            std::string ids;
            for (const SbsXml* g : graphs) {
                ids += (ids.empty() ? "" : ", ") + g->childV("identifier");
            }
            return fail("the package has {} graphs ({}): name one with \"graph\"", graphs.size(), ids);
        }
        target = graphs[0];
    } else {
        for (SbsXml* g : graphs) {
            if (g->childV("identifier") == graph) {
                target = g;
            }
        }
        if (target == nullptr) {
            return fail("the package has no graph '{}'", graph);
        }
    }
    if (target->child("compNodes") == nullptr) {
        ensureGraphChild(*target, "compNodes");
    }
    const std::vector<SbsProblem> before = checkSbs(root, catalogue);
    Editor ed(root, *target, catalogue);
    for (std::size_t i = 0; i < ops.size(); ++i) {
        if (auto r = ed.apply(ops[i]); !r) {
            return fail("edit {} ({}) was not applied: {}", i + 1, ops[i].is_object() ? ops[i].value("op", std::string{"?"}) : "?",
                        r.error().message);
        }
    }
    const std::vector<SbsProblem> after = checkSbs(root, catalogue);
    SbsEditResult res;
    for (const SbsProblem& p : after) {
        if (std::find(before.begin(), before.end(), p) == before.end()) {
            res.introduced.push_back(p);
        }
    }
    json problems = json::array();
    for (const SbsProblem& p : after) {
        if (problems.size() < 20) {
            problems.push_back(p.toJson());
        }
    }
    res.report = json{{"applied", ed.applied}, {"created", ed.created}, {"problems", problems}};
    res.xml = writeSbsXml(root);
    return res;
}

} // namespace avgen::ai
