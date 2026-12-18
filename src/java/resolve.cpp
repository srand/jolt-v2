#include "java/resolve.hpp"
#include "java/xml.hpp"
#include "files/paths.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <set>

namespace jolt::java {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string hexSha256(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

// A dependency as a POM declares it, its values not yet interpolated.
struct Dep {
    std::string group, artifact, version, classifier, type, scope;
    std::string optional;
    std::vector<std::pair<std::string, std::string>> exclusions;  // groupId, artifactId; * matches any
};

// A POM's model with its parents' merged in (JAVA-002 rule 3): values as
// written, interpolated once the whole model is known.
struct RawModel {
    std::string group, artifact, version;
    std::map<std::string, std::string> props;
    std::vector<Dep> deps;     // later entries of one key replace earlier ones
    std::vector<Dep> managed;  // likewise
    std::optional<Dep> relocation;
    std::string parent_version, parent_group;
};

// A model interpolated: its dependencies and managed versions.
struct Model {
    Coordinate self;
    std::vector<Dep> deps;
    std::vector<Dep> managed;  // with the imported BOMs' after its own
    std::optional<Coordinate> relocation;
};

std::string depKey(const Dep& d) { return d.group + ":" + d.artifact + ":" + (d.type.empty() ? "jar" : d.type) + ":" + d.classifier; }

void upsert(std::vector<Dep>& to, const Dep& d) {
    auto it = std::find_if(to.begin(), to.end(), [&](const Dep& x) { return depKey(x) == depKey(d); });
    if (it == to.end()) to.push_back(d);
    else *it = d;
}

Dep depOf(const xml::Element& e) {
    Dep d;
    d.group = e.ChildText("groupId").value_or("");
    d.artifact = e.ChildText("artifactId").value_or("");
    d.version = e.ChildText("version").value_or("");
    d.classifier = e.ChildText("classifier").value_or("");
    d.type = e.ChildText("type").value_or("");
    d.scope = e.ChildText("scope").value_or("");
    d.optional = e.ChildText("optional").value_or("");
    if (const xml::Element* ex = e.Child("exclusions")) {
        for (const auto* x : ex->Children("exclusion")) d.exclusions.emplace_back(x->ChildText("groupId").value_or("*"), x->ChildText("artifactId").value_or("*"));
    }
    return d;
}

// What a model element (a project or a profile) declares.
void declared(const xml::Element& e, RawModel& m) {
    if (const xml::Element* p = e.Child("properties")) {
        for (const auto& c : p->children) m.props[c->name] = c->Trimmed();
    }
    if (const xml::Element* ds = e.Child("dependencies")) {
        for (const auto* d : ds->Children("dependency")) upsert(m.deps, depOf(*d));
    }
    if (const xml::Element* dm = e.Child("dependencyManagement")) {
        if (const xml::Element* ds = dm->Child("dependencies")) {
            for (const auto* d : ds->Children("dependency")) upsert(m.managed, depOf(*d));
        }
    }
}

class Resolver {
public:
    Resolver(const LockRequest& r, const RepositoryFetch& f) : req_(r), fetch_(f) {}

    std::variant<Lock, std::string> Run();

private:
    using Chain = std::vector<std::string>;
    const LockRequest& req_;
    const RepositoryFetch& fetch_;
    std::map<std::string, std::variant<std::shared_ptr<const RawModel>, std::string>> raw_;
    std::map<std::string, std::variant<std::shared_ptr<const Model>, std::string>> models_;
    std::map<std::string, std::variant<std::vector<std::string>, std::string>> metadata_;
    std::set<std::string> inProgress_;

    std::string fail(const std::string& what, const std::string& why, const Chain& chain = {}) const {
        std::string required;
        if (chain.size() > 1) {
            for (const auto& c : chain) required += (required.empty() ? "" : " > ") + c;
            required = " (required by " + required + ")";
        }
        return std::format("the java toolchain \"{}\": {}: {}{}", req_.toolchain, what, why, required);
    }

    static std::string pomPath(const Coordinate& c) {
        Coordinate p = c;
        p.classifier.clear();
        return p.VersionDir() + "/" + c.artifact + "-" + c.version + ".pom";
    }

    std::variant<std::shared_ptr<const RawModel>, std::string> rawModel(const Coordinate& c, const Chain& chain);
    std::variant<std::shared_ptr<const Model>, std::string> model(const Coordinate& c, const Chain& chain);
    std::variant<std::vector<std::string>, std::string> versions(const std::string& group, const std::string& artifact, const Chain& chain);
};

std::variant<std::shared_ptr<const RawModel>, std::string> Resolver::rawModel(const Coordinate& c, const Chain& chain) {
    using R = std::variant<std::shared_ptr<const RawModel>, std::string>;
    const std::string key = c.GA() + ":" + c.version;
    if (auto it = raw_.find(key); it != raw_.end()) return it->second;
    if (!inProgress_.insert("raw " + key).second) return R(std::in_place_index<1>, fail(key, "its POM is its own parent", chain));
    auto done = [&](R r) {
        inProgress_.erase("raw " + key);
        // An error isn't kept: it names the chain that reached it.
        if (r.index() == 1) return r;
        return raw_.emplace(key, std::move(r)).first->second;
    };
    Fetched f = fetch_(pomPath(c));
    if (!f.content) {
        if (f.not_found) return done(R(std::in_place_index<1>, fail(key, "the repository has no POM of it (404)", chain)));
        return done(R(std::in_place_index<1>, fail(key, f.error, chain)));
    }
    auto parsed = xml::Parse(*f.content);
    if (auto* e = std::get_if<std::string>(&parsed)) return done(R(std::in_place_index<1>, fail(key, "its POM isn't valid XML: " + *e, chain)));
    const xml::Element& root = *std::get<0>(parsed);
    if (root.name != "project") return done(R(std::in_place_index<1>, fail(key, std::format("its POM's root element is <{}>, not <project>", root.name), chain)));
    auto m = std::make_shared<RawModel>();
    if (const xml::Element* p = root.Child("parent")) {
        Coordinate pc;
        pc.group = p->ChildText("groupId").value_or("");
        pc.artifact = p->ChildText("artifactId").value_or("");
        pc.version = p->ChildText("version").value_or("");
        if (pc.group.empty() || pc.artifact.empty() || pc.version.empty()) {
            return done(R(std::in_place_index<1>, fail(key, "its POM names a parent without groupId, artifactId or version", chain)));
        }
        Chain sub = chain;
        sub.push_back(pc.GA() + ":" + pc.version + " (parent)");
        auto parent = rawModel(pc, sub);
        if (auto* e = std::get_if<std::string>(&parent)) return done(R(std::in_place_index<1>, *e));
        *m = *std::get<0>(parent);
        m->relocation.reset();
        m->parent_group = pc.group;
        m->parent_version = pc.version;
    }
    m->group = root.ChildText("groupId").value_or(m->group);
    m->artifact = root.ChildText("artifactId").value_or(c.artifact);
    m->version = root.ChildText("version").value_or(m->version);
    declared(root, *m);
    // The profiles that are active by default (rule 3).
    if (const xml::Element* ps = root.Child("profiles")) {
        for (const auto* p : ps->Children("profile")) {
            const xml::Element* a = p->Child("activation");
            if (a && a->ChildText("activeByDefault").value_or("") == "true") declared(*p, *m);
        }
    }
    if (const xml::Element* dm = root.Child("distributionManagement")) {
        if (const xml::Element* r = dm->Child("relocation")) {
            Dep d;
            d.group = r->ChildText("groupId").value_or("");
            d.artifact = r->ChildText("artifactId").value_or("");
            d.version = r->ChildText("version").value_or("");
            m->relocation = d;
        }
    }
    return done(R(std::in_place_index<0>, std::move(m)));
}

std::variant<std::shared_ptr<const Model>, std::string> Resolver::model(const Coordinate& c, const Chain& chain) {
    using R = std::variant<std::shared_ptr<const Model>, std::string>;
    const std::string key = c.GA() + ":" + c.version;
    if (auto it = models_.find(key); it != models_.end()) return it->second;
    if (!inProgress_.insert("model " + key).second) return R(std::in_place_index<1>, fail(key, "its POM imports itself", chain));
    auto done = [&](R r) {
        inProgress_.erase("model " + key);
        if (r.index() == 1) return r;
        return models_.emplace(key, std::move(r)).first->second;
    };
    auto raw = rawModel(c, chain);
    if (auto* e = std::get_if<std::string>(&raw)) return done(R(std::in_place_index<1>, *e));
    const RawModel& rm = *std::get<0>(raw);
    // The properties of the project, its parents and project.* fields.
    std::map<std::string, std::string> props = rm.props;
    const std::string group = rm.group.empty() ? c.group : rm.group;
    const std::string version = rm.version.empty() ? c.version : rm.version;
    for (const char* prefix : {"project.", "pom.", ""}) {
        props[std::string(prefix) + "groupId"] = group;
        props[std::string(prefix) + "artifactId"] = rm.artifact;
        props[std::string(prefix) + "version"] = version;
    }
    if (!rm.parent_version.empty()) {
        for (const char* prefix : {"project.parent.", "parent."}) {
            props[std::string(prefix) + "version"] = rm.parent_version;
            props[std::string(prefix) + "groupId"] = rm.parent_group;
        }
    }
    std::string undefined;
    std::function<std::string(const std::string&, int)> interpolate = [&](const std::string& s, int depth) -> std::string {
        std::string out;
        for (std::size_t k = 0; k < s.size();) {
            std::size_t open = s.find("${", k);
            if (open == std::string::npos) {
                out += s.substr(k);
                break;
            }
            std::size_t close = s.find('}', open);
            if (close == std::string::npos) {
                out += s.substr(k);
                break;
            }
            out += s.substr(k, open - k);
            const std::string name = s.substr(open + 2, close - open - 2);
            auto it = props.find(name);
            if (it == props.end() || depth > 16) {
                if (undefined.empty()) undefined = name;
            } else {
                out += interpolate(it->second, depth + 1);
            }
            k = close + 1;
        }
        return out;
    };
    auto interp = [&](Dep d) {
        for (auto* f : {&d.group, &d.artifact, &d.version, &d.classifier, &d.type, &d.scope, &d.optional}) *f = interpolate(*f, 0);
        return d;
    };
    auto m = std::make_shared<Model>();
    m->self = c;
    for (const auto& d : rm.deps) m->deps.push_back(interp(d));
    std::vector<Dep> imports;
    for (const auto& d : rm.managed) {
        Dep x = interp(d);
        if (x.scope == "import" && x.type == "pom") imports.push_back(x);
        else m->managed.push_back(x);
    }
    if (rm.relocation) {
        Dep r = interp(*rm.relocation);
        Coordinate to = c;
        if (!r.group.empty()) to.group = r.group;
        if (!r.artifact.empty()) to.artifact = r.artifact;
        if (!r.version.empty()) to.version = r.version;
        if (!(to == c)) m->relocation = to;
    }
    if (!undefined.empty()) {
        return done(R(std::in_place_index<1>, fail(key, std::format("its POM uses the property ${{{}}}, which isn't defined", undefined), chain)));
    }
    // The BOMs it imports, whose managed versions come after its own.
    for (const auto& i : imports) {
        Coordinate bc{i.group, i.artifact, i.version, ""};
        Chain sub = chain;
        sub.push_back(bc.GA() + ":" + bc.version + " (imported BOM)");
        auto bom = model(bc, sub);
        if (auto* e = std::get_if<std::string>(&bom)) return done(R(std::in_place_index<1>, *e));
        for (const auto& d : std::get<0>(bom)->managed) {
            if (std::none_of(m->managed.begin(), m->managed.end(), [&](const Dep& x) { return depKey(x) == depKey(d); })) m->managed.push_back(d);
        }
    }
    return done(R(std::in_place_index<0>, std::move(m)));
}

std::variant<std::vector<std::string>, std::string> Resolver::versions(const std::string& group, const std::string& artifact, const Chain& chain) {
    using R = std::variant<std::vector<std::string>, std::string>;
    const std::string ga = group + ":" + artifact;
    if (auto it = metadata_.find(ga); it != metadata_.end()) return it->second;
    Coordinate c{group, artifact, "", ""};
    Fetched f = fetch_(c.ArtifactDir() + "/maven-metadata.xml");
    R r;
    if (!f.content) {
        r = R(std::in_place_index<1>, fail(ga, f.not_found ? "the repository has no maven-metadata.xml of it (404)" : f.error, chain));
    } else if (auto parsed = xml::Parse(*f.content); parsed.index() == 1) {
        r = R(std::in_place_index<1>, fail(ga, "its maven-metadata.xml isn't valid XML: " + std::get<1>(parsed), chain));
    } else {
        std::vector<std::string> vs;
        const xml::Element& root = *std::get<0>(parsed);
        if (const xml::Element* v = root.Child("versioning")) {
            if (const xml::Element* l = v->Child("versions")) {
                for (const auto* x : l->Children("version")) vs.push_back(x->Trimmed());
            }
        }
        r = R(std::in_place_index<0>, std::move(vs));
    }
    return metadata_.emplace(ga, std::move(r)).first->second;
}

bool excluded(const std::vector<std::pair<std::string, std::string>>& exclusions, const std::string& group, const std::string& artifact) {
    return std::any_of(exclusions.begin(), exclusions.end(),
                       [&](const auto& e) { return (e.first == "*" || e.first == group) && (e.second == "*" || e.second == artifact); });
}

std::variant<Lock, std::string> Resolver::Run() {
    using R = std::variant<Lock, std::string>;
    // The definition's exclusions, of the whole graph.
    std::vector<std::pair<std::string, std::string>> global;
    for (const auto& e : req_.exclusions) {
        if (auto c = ParseCoordinate(e, true)) global.emplace_back(c->group, c->artifact);
    }
    // The versions the definition's boms manage, the first bom's winning.
    std::map<std::string, std::string> managed;  // by Id
    for (const auto& b : req_.boms) {
        auto c = ParseCoordinate(b);
        if (!c) return R(std::in_place_index<1>, fail(b, "isn't <groupId>:<artifactId>:<version>"));
        auto m = model(*c, {c->GA() + ":" + c->version});
        if (auto* e = std::get_if<std::string>(&m)) return R(std::in_place_index<1>, *e);
        for (const auto& d : std::get<0>(m)->managed) {
            if (d.version.empty()) continue;
            Coordinate x{d.group, d.artifact, d.version, d.classifier};
            managed.emplace(x.Id(), d.version);
        }
    }
    // The versions the definition writes.
    std::map<std::string, std::string> pinned;  // by Id
    std::vector<Coordinate> roots;
    for (const auto& a : req_.artifacts) {
        auto c = ParseCoordinate(a, true);
        if (!c) return R(std::in_place_index<1>, fail(a, "isn't <groupId>:<artifactId>[:<version>]"));
        if (c->version.empty()) {
            auto it = managed.find(c->Id());
            if (it == managed.end()) return R(std::in_place_index<1>, fail(a, "it has no version, and none of the toolchain's boms manages it"));
            c->version = it->second;
        } else {
            pinned[c->Id()] = c->version;
        }
        if (IsSnapshot(c->version)) return R(std::in_place_index<1>, fail(c->Key(), "a -SNAPSHOT version can't be locked"));
        roots.push_back(*c);
    }
    std::map<std::string, std::set<std::string>> requested;  // by Id: every version asked for anywhere
    auto choose = [&](const std::string& id) -> std::string {
        if (auto it = pinned.find(id); it != pinned.end()) return it->second;
        if (auto it = managed.find(id); it != managed.end()) return it->second;
        const auto& vs = requested.at(id);
        return *std::max_element(vs.begin(), vs.end(), [](const std::string& a, const std::string& b) { return CompareVersions(a, b) < 0; });
    };
    for (const auto& r : roots) requested[r.Id()].insert(r.version);

    struct Node {
        Coordinate c;  // Id and its version
        std::vector<std::pair<std::string, std::string>> exclusions;
        Chain chain;
        // Whether its version is the one the dependency asks for, rather
        // than a higher one another asks for.
        bool exact = true;
    };
    std::map<std::string, Coordinate> coordinates;          // by Id
    std::map<std::string, std::set<std::string>> children;  // by Id: the Ids it depends on
    std::map<std::string, Chain> chainOf;                    // by Id: how it was first reached
    for (int pass = 0;; ++pass) {
        if (pass > 64) return R(std::in_place_index<1>, fail(req_.artifacts.empty() ? std::string("the artifacts") : req_.artifacts.front(), "the versions don't settle"));
        std::map<std::string, std::string> now;
        for (const auto& [id, _] : requested) now[id] = choose(id);
        coordinates.clear();
        children.clear();
        chainOf.clear();
        std::set<std::string> exactChain;
        std::map<std::string, std::vector<std::vector<std::pair<std::string, std::string>>>> seen;
        std::deque<Node> queue;
        std::map<std::string, std::string> deferred;  // by Id: the error of a node that wasn't exact
        for (const auto& r : roots) {
            Coordinate c = r;
            c.version = now.at(r.Id());
            queue.push_back(Node{c, global, {c.Key()}});
        }
        while (!queue.empty()) {
            Node n = std::move(queue.front());
            queue.pop_front();
            const std::string id = n.c.Id();
            // The chain an error of its jar names: one that asks for its
            // version, if any does.
            if (n.exact && exactChain.insert(id).second) chainOf[id] = n.chain;
            else chainOf.emplace(id, n.chain);
            // Reached before with exclusions that leave out no more than
            // these: nothing new below it.
            auto& before = seen[id];
            std::sort(n.exclusions.begin(), n.exclusions.end());
            n.exclusions.erase(std::unique(n.exclusions.begin(), n.exclusions.end()), n.exclusions.end());
            bool covered = std::any_of(before.begin(), before.end(), [&](const auto& b) {
                return std::includes(n.exclusions.begin(), n.exclusions.end(), b.begin(), b.end());
            });
            if (covered) continue;
            before.push_back(n.exclusions);
            auto m = model(n.c, n.chain);
            if (auto* e = std::get_if<std::string>(&m)) {
                // An error names the chain that asks for that version:
                // one reached through a request of another version waits
                // for it (rule 7).
                if (!n.exact) {
                    deferred.emplace(id, *e);
                    seen.erase(id);
                    continue;
                }
                return R(std::in_place_index<1>, *e);
            }
            const Model& model = *std::get<0>(m);
            // A relocated artifact is the one it names (rule 3).
            if (model.relocation) {
                Coordinate to = *model.relocation;
                to.classifier = n.c.classifier;
                requested[to.Id()].insert(to.version);
                if (!now.contains(to.Id())) now[to.Id()] = to.version;
                Node next = n;
                next.c = to;
                next.c.version = now.at(to.Id());
                next.chain.push_back(next.c.Key());
                // Who depends on it depends on the relocated artifact.
                for (auto& [parent, kids] : children) {
                    if (kids.erase(id)) kids.insert(to.Id());
                }
                queue.push_back(std::move(next));
                continue;
            }
            coordinates[id] = n.c;
            children[id];
            for (const auto& d : model.deps) {
                const std::string scope = d.scope.empty() ? "compile" : d.scope;
                if (scope != "compile" && scope != "runtime") continue;
                if (d.optional == "true") continue;
                if (excluded(n.exclusions, d.group, d.artifact)) continue;
                Coordinate dc{d.group, d.artifact, d.version, d.classifier};
                Chain chain = n.chain;
                std::string type = d.type;
                std::string v = d.version;
                // A version or type the POM's dependencyManagement gives.
                for (const auto& md : model.managed) {
                    if (md.group == d.group && md.artifact == d.artifact && md.classifier == d.classifier &&
                        (md.type.empty() ? std::string("jar") : md.type) == (type.empty() ? std::string("jar") : type)) {
                        if (v.empty()) v = md.version;
                        break;
                    }
                }
                if (!type.empty() && type != "jar") {
                    chain.push_back(dc.GA() + (v.empty() ? std::string() : ":" + v));
                    return R(std::in_place_index<1>, fail(dc.GA() + (v.empty() ? std::string() : ":" + v), std::format("its type is {}, not jar", type), chain));
                }
                if (v.empty()) {
                    chain.push_back(dc.GA());
                    return R(std::in_place_index<1>, fail(dc.GA(), std::format("the POM of {} gives it no version", n.c.Key()), chain));
                }
                // A range: the highest version the repository lists in it.
                if (IsRange(v)) {
                    auto range = ParseRange(v);
                    chain.push_back(dc.GA() + ":" + v);
                    if (!range) return R(std::in_place_index<1>, fail(dc.GA() + ":" + v, "the version range can't be read", chain));
                    auto listed = versions(d.group, d.artifact, chain);
                    if (auto* e = std::get_if<std::string>(&listed)) return R(std::in_place_index<1>, *e);
                    std::optional<std::string> best;
                    for (const auto& x : std::get<0>(listed)) {
                        if (IsSnapshot(x) || !range->Contains(x)) continue;
                        if (!best || CompareVersions(*best, x) < 0) best = x;
                    }
                    if (!best) return R(std::in_place_index<1>, fail(dc.GA() + ":" + v, "no version of its maven-metadata.xml is in the range", chain));
                    v = *best;
                    chain.pop_back();
                }
                dc.version = v;
                if (IsSnapshot(v)) {
                    chain.push_back(dc.Key());
                    return R(std::in_place_index<1>, fail(dc.Key(), "a -SNAPSHOT version can't be locked", chain));
                }
                requested[dc.Id()].insert(v);
                if (!now.contains(dc.Id())) now[dc.Id()] = choose(dc.Id());
                children[id].insert(dc.Id());
                Node next;
                next.c = dc;
                next.c.version = now.at(dc.Id());
                next.exact = v == next.c.version;
                next.exclusions = n.exclusions;
                next.exclusions.insert(next.exclusions.end(), d.exclusions.begin(), d.exclusions.end());
                next.chain = n.chain;
                next.chain.push_back(next.c.Key());
                queue.push_back(std::move(next));
            }
        }
        // Settled when every version chosen is what the requests choose.
        std::map<std::string, std::string> after;
        for (const auto& [id, _] : requested) after[id] = choose(id);
        for (const auto& [id, e] : deferred) {
            if (after.at(id) == now.at(id)) return R(std::in_place_index<1>, e);
        }
        bool settled = true;
        for (const auto& [id, c] : coordinates) settled = settled && after.at(id) == c.version;
        if (settled) break;
    }
    // The lock, with the sha256 of each jar (rule 5).
    Lock lock;
    lock.input_hash = InputHash(req_.artifacts, req_.boms, req_.exclusions);
    for (const auto& [id, c] : coordinates) {
        if (IsSnapshot(c.version)) return R(std::in_place_index<1>, fail(c.Key(), "a -SNAPSHOT version can't be locked", chainOf.at(id)));
        Fetched f = fetch_(c.JarPath());
        if (!f.content) {
            return R(std::in_place_index<1>, fail(c.Key(), f.not_found ? "the repository has no jar of it (404)" : f.error, chainOf.at(id)));
        }
        LockEntry e;
        e.coordinate = c;
        e.sha256 = hexSha256(*f.content);
        for (const auto& kid : children.at(id)) {
            if (auto it = coordinates.find(kid); it != coordinates.end()) e.deps.push_back(it->second.Key());
        }
        std::sort(e.deps.begin(), e.deps.end());
        e.deps.erase(std::unique(e.deps.begin(), e.deps.end()), e.deps.end());
        lock.entries[c.Key()] = std::move(e);
    }
    return lock;
}

}  // namespace

std::variant<Lock, std::string> Resolve(const LockRequest& request, const RepositoryFetch& fetch) { return Resolver(request, fetch).Run(); }

std::vector<std::string> LockChanges(const std::optional<Lock>& old, const Lock& now) {
    std::map<std::string, std::string> before, after;  // by Id
    if (old) {
        for (const auto& [k, e] : old->entries) before[e.coordinate.Id()] = e.coordinate.version;
    }
    for (const auto& [k, e] : now.entries) after[e.coordinate.Id()] = e.coordinate.version;
    std::vector<std::string> out;
    for (const auto& [id, v] : after) {
        auto it = before.find(id);
        if (it == before.end()) out.push_back(std::format("  added {} {}", id, v));
        else if (it->second != v) out.push_back(std::format("  changed {} {} -> {}", id, it->second, v));
    }
    for (const auto& [id, v] : before) {
        if (!after.contains(id)) out.push_back(std::format("  removed {} {}", id, v));
    }
    return out;
}

RepositoryFetch HttpFetch(const std::string& repository, const download::Options& o, const std::string& tmp) {
    const std::string repo = RepositoryOf(repository);
    return [repo, o, tmp](const std::string& path) -> Fetched {
        Fetched f;
        download::Job j;
        j.method = "GET";
        j.url = repo + "/" + path;
        j.redirect = "follow";
        j.extract = false;
        j.filename = filepath::Base(path).str();
        (void)os::MkdirAll(tmp, 0777);
        const std::string file = filepath::Join(tmp, "fetched").str();
        if (auto err = download::Fetch(j, file, o)) {
            f.not_found = err->find("status 404") != std::string::npos;
            f.error = *err;
            (void)os::Remove(file);
            return f;
        }
        auto [data, rerr] = os::ReadFile(file);
        (void)os::Remove(file);
        if (rerr) {
            f.error = std::format("{}: can't read what was fetched: {}", j.url, rerr.Error().str());
            return f;
        }
        f.content = std::string(gopp::asStringView(data));
        return f;
    };
}

}  // namespace jolt::java
