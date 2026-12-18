#include "k8s/helm.hpp"

#include "k8s/manifests.hpp"
#include "files/paths.hpp"
#include "oci/oci.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/yaml.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <set>

namespace jolt::k8s {

namespace yaml = gopp::yaml;
namespace json = gopp::json;
namespace gos = gopp::os;
namespace filepath = jolt::paths;

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string hexOf(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

std::string quote(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else out += c;
        }
    }
    return out + "\"";
}

int lineAt(std::string_view text, std::size_t offset) {
    offset = std::min(offset, text.size());
    return 1 + static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(offset), '\n'));
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

bool isFile(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    return !err && !fi->IsDir();
}

// A scalar's text, or "".
std::string scalar(const yaml::Node* n) { return n && n->Kind == yaml::ScalarNode ? n->Value.str() : std::string(); }

// A node as canonical JSON: keys sorted, no spaces.
std::string canonical(const yaml::Node* n, int depth = 0) {
    if (!n || depth > 100) return "null";
    while (n->Kind == yaml::AliasNode && n->Alias) n = n->Alias.get();
    if (n->Kind == yaml::MappingNode) {
        std::map<std::string, std::string> m;
        for (std::size_t k = 0; k + 1 < n->Content.size(); k += 2) m[n->Content[k]->Value.str()] = canonical(n->Content[k + 1].get(), depth + 1);
        std::string s = "{";
        for (const auto& [k, v] : m) s += (s.size() > 1 ? "," : "") + quote(k) + ":" + v;
        return s + "}";
    }
    if (n->Kind == yaml::SequenceNode) {
        std::string s = "[";
        for (const auto& c : n->Content) s += (s.size() > 1 ? "," : "") + canonical(c.get(), depth + 1);
        return s + "]";
    }
    const std::string tag = n->ShortTag().str();
    if (tag == "!!null") return "null";
    if (tag == "!!bool" || tag == "!!int" || tag == "!!float") return n->Value.str();
    return quote(n->Value.view());
}

// A parsed version, a constraint term's: partial (with how many parts it
// has) or a wildcard.
struct Partial {
    Version v;
    int parts = 0;  // 0 for a wildcard
};

std::optional<Partial> parsePartial(std::string_view s) {
    if (s.starts_with("v") || s.starts_with("V")) s.remove_prefix(1);
    Partial p;
    std::string_view core = s;
    std::string_view pre;
    if (auto plus = core.find('+'); plus != std::string_view::npos) core = core.substr(0, plus);
    if (auto dash = core.find('-'); dash != std::string_view::npos) {
        pre = core.substr(dash + 1);
        core = core.substr(0, dash);
    }
    std::uint64_t* fields[] = {&p.v.major, &p.v.minor, &p.v.patch};
    int n = 0;
    std::size_t at = 0;
    while (at <= core.size()) {
        std::size_t dot = core.find('.', at);
        std::string_view part = core.substr(at, dot == std::string_view::npos ? std::string_view::npos : dot - at);
        if (n >= 3 || part.empty()) return std::nullopt;
        if (part == "x" || part == "X" || part == "*") {
            // Only wildcards after a wildcard: 1.x.x, not x.2.
            for (std::size_t rest = dot; rest != std::string_view::npos;) {
                std::size_t next = core.find('.', rest + 1);
                std::string_view w = core.substr(rest + 1, next == std::string_view::npos ? std::string_view::npos : next - rest - 1);
                if (w != "x" && w != "X" && w != "*") return std::nullopt;
                rest = next;
            }
            break;
        }
        auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), *fields[n]);
        if (ec != std::errc() || ptr != part.data() + part.size()) return std::nullopt;
        ++n;
        if (dot == std::string_view::npos) break;
        at = dot + 1;
    }
    p.parts = n;
    for (std::size_t a = 0; !pre.empty() && a <= pre.size();) {
        std::size_t dot = pre.find('.', a);
        std::string_view id = pre.substr(a, dot == std::string_view::npos ? std::string_view::npos : dot - a);
        if (id.empty()) return std::nullopt;
        p.v.pre.emplace_back(id);
        if (dot == std::string_view::npos) break;
        a = dot + 1;
    }
    p.v.text = std::string(s);
    return p;
}

Version bump(Version v, int part) {
    v.pre.clear();
    if (part == 0) {
        ++v.major;
        v.minor = v.patch = 0;
    } else if (part == 1) {
        ++v.minor;
        v.patch = 0;
    } else {
        ++v.patch;
    }
    return v;
}

}  // namespace

std::optional<Version> ParseVersion(std::string_view s) {
    auto p = parsePartial(trim(s));
    if (!p || p->parts == 0) return std::nullopt;
    p->v.text = std::string(trim(s));
    return p->v;
}

int Compare(const Version& a, const Version& b) {
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.pre.empty() || b.pre.empty()) return a.pre.empty() == b.pre.empty() ? 0 : a.pre.empty() ? 1 : -1;
    for (std::size_t k = 0; k < std::min(a.pre.size(), b.pre.size()); ++k) {
        const std::string &x = a.pre[k], &y = b.pre[k];
        const bool nx = std::all_of(x.begin(), x.end(), ::isdigit), ny = std::all_of(y.begin(), y.end(), ::isdigit);
        if (nx && ny) {
            if (x.size() != y.size()) return x.size() < y.size() ? -1 : 1;
            if (x != y) return x < y ? -1 : 1;
        } else if (nx != ny) {
            return nx ? -1 : 1;
        } else if (x != y) {
            return x < y ? -1 : 1;
        }
    }
    if (a.pre.size() != b.pre.size()) return a.pre.size() < b.pre.size() ? -1 : 1;
    return 0;
}

std::optional<Constraint> Constraint::Parse(std::string_view text) {
    Constraint c;
    std::string s(trim(text));
    if (s.empty()) return std::nullopt;
    for (std::size_t at = 0; at <= s.size();) {
        std::size_t bar = s.find("||", at);
        std::string group = s.substr(at, bar == std::string::npos ? std::string::npos : bar - at);
        at = bar == std::string::npos ? s.size() + 1 : bar + 2;
        // Tokens, with an operator joined to the version after it.
        std::replace(group.begin(), group.end(), ',', ' ');
        std::vector<std::string> tokens;
        for (std::size_t k = 0; k < group.size();) {
            while (k < group.size() && group[k] == ' ') ++k;
            std::size_t e = group.find(' ', k);
            if (k < group.size()) tokens.push_back(group.substr(k, e == std::string::npos ? std::string::npos : e - k));
            k = e == std::string::npos ? group.size() : e;
        }
        std::vector<std::string> joined;
        for (std::size_t k = 0; k < tokens.size(); ++k) {
            const std::string& t = tokens[k];
            if (!t.empty() && t.find_first_not_of("<>=!~^") == std::string::npos && k + 1 < tokens.size()) {
                joined.push_back(t + tokens[++k]);
            } else {
                joined.push_back(t);
            }
        }
        if (joined.empty()) return std::nullopt;
        std::vector<Term> terms;
        for (std::size_t k = 0; k < joined.size(); ++k) {
            // A hyphen range: a - b.
            if (k + 2 < joined.size() && joined[k + 1] == "-") {
                auto lo = parsePartial(joined[k]);
                auto hi = parsePartial(joined[k + 2]);
                if (!lo || !hi) return std::nullopt;
                terms.push_back(Term{">=", lo->v});
                if (hi->parts == 3) terms.push_back(Term{"<=", hi->v});
                else if (hi->parts > 0) terms.push_back(Term{"<", bump(hi->v, hi->parts - 1)});
                c.pre_ = c.pre_ || !lo->v.pre.empty() || !hi->v.pre.empty();
                k += 2;
                continue;
            }
            std::string t = joined[k];
            std::string op;
            for (const char* o : {">=", "=>", "<=", "=<", "!=", "~>", ">", "<", "=", "~", "^"}) {
                if (t.starts_with(o)) {
                    op = o;
                    break;
                }
            }
            auto p = parsePartial(t.substr(op.size()));
            if (!p) return std::nullopt;
            if (op == "=>") op = ">=";
            if (op == "=<") op = "<=";
            if (op == "~>") op = "~";
            c.pre_ = c.pre_ || !p->v.pre.empty();
            const Version& v = p->v;
            if (p->parts == 0) {
                if (op.empty() || op == "=" || op == ">=" || op == "<=" || op == "~" || op == "^") terms.push_back(Term{">=", Version{}});
                else return std::nullopt;
                continue;
            }
            if (op.empty() || op == "=") {
                if (p->parts == 3) {
                    terms.push_back(Term{"=", v});
                } else {
                    terms.push_back(Term{">=", v});
                    terms.push_back(Term{"<", bump(v, p->parts - 1)});
                }
            } else if (op == "^") {
                terms.push_back(Term{">=", v});
                int part = v.major > 0 || p->parts == 1 ? 0 : (v.minor > 0 || p->parts == 2) ? 1 : 2;
                terms.push_back(Term{"<", bump(v, part)});
            } else if (op == "~") {
                terms.push_back(Term{">=", v});
                terms.push_back(Term{"<", bump(v, p->parts == 1 ? 0 : 1)});
            } else if (op == "<=" && p->parts < 3) {
                terms.push_back(Term{"<", bump(v, p->parts - 1)});
            } else if (op == ">" && p->parts < 3) {
                terms.push_back(Term{">=", bump(v, p->parts - 1)});
            } else {
                terms.push_back(Term{op, v});
            }
        }
        c.any_.push_back(std::move(terms));
    }
    return c;
}

bool Constraint::Matches(const Version& v) const {
    if (!v.pre.empty() && !pre_) return false;
    for (const auto& all : any_) {
        bool ok = true;
        for (const auto& t : all) {
            const int c = Compare(v, t.v);
            if ((t.op == "=" && c != 0) || (t.op == "!=" && c == 0) || (t.op == ">" && c <= 0) || (t.op == ">=" && c < 0) || (t.op == "<" && c >= 0) ||
                (t.op == "<=" && c > 0)) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

std::optional<std::string> Highest(const Constraint& c, const std::vector<std::string>& versions) {
    std::optional<Version> best;
    for (const auto& s : versions) {
        auto v = ParseVersion(s);
        if (!v || !c.Matches(*v)) continue;
        if (!best || Compare(*v, *best) > 0) best = v;
    }
    if (!best) return std::nullopt;
    return best->text;
}

std::variant<Chart, std::string> ParseChart(std::string_view text) {
    yaml::Node n;
    if (auto err = yaml::Unmarshal(text, &n)) return std::format("it isn't valid YAML: {}", err.Error().str());
    const yaml::Node* root = n.Kind == yaml::DocumentNode && !n.Content.empty() ? n.Content[0].get() : nullptr;
    if (!root || root->Kind != yaml::MappingNode) return std::string("it isn't a mapping");
    Chart c;
    c.name = scalar(Get(root, "name"));
    c.version = scalar(Get(root, "version"));
    const yaml::Node* deps = Get(root, "dependencies");
    if (deps && deps->Kind == yaml::SequenceNode) {
        for (std::size_t k = 0; k < deps->Content.size(); ++k) {
            const yaml::Node* d = deps->Content[k].get();
            ChartDependency cd;
            cd.name = scalar(Get(d, "name"));
            cd.version = scalar(Get(d, "version"));
            cd.repository = scalar(Get(d, "repository"));
            cd.alias = scalar(Get(d, "alias"));
            if (cd.name.empty()) return std::format("its dependency {} has no name", k + 1);
            c.dependencies.push_back(std::move(cd));
        }
    } else if (deps && !(deps->Kind == yaml::ScalarNode && deps->ShortTag().view() == "!!null")) {
        return std::string("its dependencies isn't a list");
    }
    c.input_hash = hexOf(deps && deps->Kind == yaml::SequenceNode ? canonical(deps) : std::string("[]"));
    return c;
}

std::variant<Lock, LockError> ParseLock(std::string_view text) {
    json::Value v;
    if (auto err = json::Unmarshal(text, &v)) {
        int line = 1;
        if (const auto* se = gopp::errors::As<json::SyntaxError>(err)) line = lineAt(text, static_cast<std::size_t>(se->offset));
        return LockError{line, {}, std::format("it isn't valid JSON: {}", err.Error().str())};
    }
    if (!v.IsObject()) return LockError{1, {}, "it isn't a JSON object"};
    if (!v["version"].IsNumber()) return LockError{0, "version", "it has no format version"};
    if (v["version"].AsNumber() != 1) return LockError{0, "version", std::format("its format version is {}, not 1", v["version"].AsNumber())};
    Lock lock;
    if (!v["input_hash"].IsString()) return LockError{0, "input_hash", "it has no input_hash"};
    lock.input_hash = v["input_hash"].AsString().str();
    const auto& deps = v["dependencies"];
    if (!deps.IsObject()) return LockError{0, "dependencies", "it has no dependencies object"};
    for (const auto& [key, e] : deps.AsObject()) {
        const std::string field = "dependencies." + key.str();
        if (!e.IsObject()) return LockError{0, field, "an entry is an object with chart, version and digest"};
        LockEntry entry;
        for (auto [name, to] : {std::pair<const char*, std::string*>{"chart", &entry.chart}, {"version", &entry.version}, {"digest", &entry.digest}}) {
            const auto& f = e[name];
            if (!f.IsString() || f.AsString().empty()) return LockError{0, field + "." + name, std::format("the entry has no {}", name)};
            *to = f.AsString().str();
        }
        if (!IsDigest(entry.digest)) return LockError{0, field + ".digest", "the digest isn't sha256: followed by 64 lower-case hexadecimal characters"};
        if (!IsChartLocation(entry.chart)) return LockError{0, field + ".chart", "the chart isn't oci://<registry>/<repository> or an http or https URL"};
        lock.dependencies.emplace(key.str(), std::move(entry));
    }
    return lock;
}

std::string WriteLock(const Lock& lock) {
    std::string s = "{\n  \"dependencies\": {";
    bool first = true;
    for (const auto& [k, e] : lock.dependencies) {
        s += first ? "\n" : ",\n";
        first = false;
        s += "    " + quote(k) + ": {\n";
        s += "      \"chart\": " + quote(e.chart) + ",\n";
        s += "      \"digest\": " + quote(e.digest) + ",\n";
        s += "      \"version\": " + quote(e.version) + "\n";
        s += "    }";
    }
    s += first ? "},\n" : "\n  },\n";
    s += "  \"input_hash\": " + quote(lock.input_hash) + ",\n";
    s += "  \"version\": 1\n}\n";
    return s;
}

bool IsDigest(const std::string& s) {
    return s.size() == 71 && s.starts_with("sha256:") && std::all_of(s.begin() + 7, s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || (c >= 'a' && c <= 'f'); });
}

std::string ChartName(const std::string& chart) {
    std::string s = chart;
    while (s.ends_with("/")) s.pop_back();
    return s.substr(s.rfind('/') + 1);
}

namespace {

std::optional<oci::Reference> ociRef(const std::string& chart) {
    if (!chart.starts_with("oci://")) return std::nullopt;
    std::string rest = chart.substr(6);
    while (rest.ends_with("/")) rest.pop_back();
    auto slash = rest.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == rest.size()) return std::nullopt;
    oci::Reference r;
    r.registry = rest.substr(0, slash);
    r.repository = rest.substr(slash + 1);
    return r;
}

bool isHttp(const std::string& s) { return s.starts_with("https://") || s.starts_with("http://"); }

// The repository URL of a chart URL <repository URL>/<name>.
std::string repositoryOf(const std::string& chart) {
    std::string s = chart;
    while (s.ends_with("/")) s.pop_back();
    return s.substr(0, s.rfind('/'));
}

std::string resolveUrl(const std::string& repo, const std::string& url) {
    if (isHttp(url)) return url;
    if (url.starts_with("/")) {
        auto scheme = repo.find("://");
        auto slash = repo.find('/', scheme + 3);
        return repo.substr(0, slash) + url;
    }
    return repo + "/" + url;
}

std::optional<std::string> fetch(const std::string& url, const std::string& file, const download::Options& o) {
    download::Job j;
    j.method = "GET";
    j.url = url;
    j.redirect = "follow";
    j.extract = false;
    j.filename = file.substr(file.rfind('/') + 1);
    return download::Fetch(j, file, o);
}

const char* const helmConfig = "application/vnd.cncf.helm.config.v1+json";
const char* const helmContent = "application/vnd.cncf.helm.chart.content.v1.tar+gzip";

}  // namespace

bool IsChartLocation(const std::string& chart) {
    if (chart.starts_with("oci://")) return ociRef(chart).has_value();
    if (!isHttp(chart)) return false;
    std::string rest = chart.substr(chart.find("://") + 3);
    return rest.find('/') != std::string::npos && rest.find('/') > 0 && !ChartName(chart).empty();
}

std::variant<std::map<std::string, std::vector<IndexEntry>>, std::string> ParseIndex(std::string_view text) {
    yaml::Node n;
    if (auto err = yaml::Unmarshal(text, &n)) return std::format("index.yaml isn't valid YAML: {}", err.Error().str());
    const yaml::Node* root = n.Kind == yaml::DocumentNode && !n.Content.empty() ? n.Content[0].get() : nullptr;
    const yaml::Node* entries = Get(root, "entries");
    if (!entries || entries->Kind != yaml::MappingNode) return std::string("index.yaml has no entries");
    std::map<std::string, std::vector<IndexEntry>> out;
    for (std::size_t k = 0; k + 1 < entries->Content.size(); k += 2) {
        const yaml::Node* list = entries->Content[k + 1].get();
        if (list->Kind != yaml::SequenceNode) continue;
        auto& to = out[entries->Content[k]->Value.str()];
        for (const auto& e : list->Content) {
            IndexEntry ie;
            ie.version = scalar(Get(e.get(), "version"));
            ie.digest = scalar(Get(e.get(), "digest"));
            if (const yaml::Node* urls = Get(e.get(), "urls"); urls && urls->Kind == yaml::SequenceNode) {
                for (const auto& u : urls->Content) ie.urls.push_back(scalar(u.get()));
            }
            to.push_back(std::move(ie));
        }
    }
    return out;
}

namespace {

// A repository's index.yaml, fetched into tmp.
std::variant<std::map<std::string, std::vector<IndexEntry>>, std::string> fetchIndex(const std::string& repo, const std::string& tmp,
                                                                                      const download::Options& o) {
    const std::string file = filepath::Join(tmp, "index.yaml").str();
    if (auto e = fetch(repo + "/index.yaml", file, o)) return *e;
    auto text = readFile(file);
    (void)gos::Remove(file);
    if (!text) return std::format("{}/index.yaml can't be read", repo);
    auto parsed = ParseIndex(*text);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}/index.yaml: {}", repo, *e);
    return parsed;
}

}  // namespace

std::optional<std::string> PullChart(const LockEntry& c, const std::string& archive, const std::string& tmp, const download::Options& o) {
    auto fail = [&](const std::string& why) { return std::optional<std::string>(std::format("the chart {} {}: {}", c.chart, c.version, why)); };
    if (auto ref = ociRef(c.chart)) {
        auto m = oci::GetManifest(*ref, c.digest, o);
        if (auto* e = std::get_if<std::string>(&m)) return fail(*e);
        const oci::Manifest& man = std::get<oci::Manifest>(m);
        if (man.digest != c.digest) return fail(std::format("the registry served a manifest with the digest {}, but the digest {} is pinned", man.digest, c.digest));
        json::Value v;
        if (json::Unmarshal(std::string_view(man.bytes), &v) || !v.IsObject()) return fail("its manifest isn't JSON");
        if (!v["config"].IsObject() || !v["config"]["mediaType"].IsString() || v["config"]["mediaType"].AsString().view() != helmConfig) {
            return fail(std::format("it isn't a Helm chart: its manifest's config isn't of the media type {}", helmConfig));
        }
        std::string layer;
        if (v["layers"].IsArray()) {
            for (const auto& l : v["layers"].AsArray()) {
                if (l["mediaType"].IsString() && l["mediaType"].AsString().view() == helmContent && l["digest"].IsString()) layer = l["digest"].AsString().str();
            }
        }
        if (layer.empty()) return fail(std::format("its manifest has no layer of the media type {}", helmContent));
        if (auto e = oci::GetBlob(*ref, layer, archive, o)) return fail(*e);
        return std::nullopt;
    }
    if (!isHttp(c.chart)) return fail("it isn't oci://<registry>/<repository> or an http or https URL");
    const std::string repo = repositoryOf(c.chart), name = ChartName(c.chart);
    auto index = fetchIndex(repo, tmp, o);
    if (auto* e = std::get_if<std::string>(&index)) return fail(*e);
    const auto& entries = std::get<0>(index);
    const IndexEntry* entry = nullptr;
    if (auto it = entries.find(name); it != entries.end()) {
        for (const auto& e : it->second) {
            if (e.version == c.version) entry = &e;
        }
    }
    if (!entry || entry->urls.empty()) return fail(std::format("{}/index.yaml has no version {} of {} with a URL", repo, c.version, name));
    if (auto e = fetch(resolveUrl(repo, entry->urls.front()), archive, o)) return fail(*e);
    auto bytes = readFile(archive);
    if (!bytes) return fail(std::format("{} can't be read", archive));
    const std::string got = "sha256:" + hexOf(*bytes);
    if (got != c.digest) return fail(std::format("the archive has the hash {}, but the digest {} is pinned", got, c.digest));
    return std::nullopt;
}

std::optional<std::string> UnpackChart(const std::string& archive, const std::string& dir) {
    download::Job j;
    j.filename = "chart.tgz";
    j.strip = 1;
    return download::Unpack(j, archive, dir);
}

namespace {

struct Locker {
    const std::string& tmp;
    const download::Options& o;
    std::set<std::string> visiting;
    std::vector<std::pair<std::string, std::string>> writes;  // file, text
    std::vector<std::string> lines;

    std::optional<std::string> lock(const std::string& dir, const std::string& shown) {
        if (!visiting.insert(filepath::Clean(dir).str()).second) return std::nullopt;
        auto text = readFile(filepath::Join(dir, "Chart.yaml").str());
        if (!text) return std::format("{}: there is no Chart.yaml", shown);
        auto parsed = ParseChart(*text);
        if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: Chart.yaml: {}", shown, *e);
        const Chart& chart = std::get<Chart>(parsed);
        Lock lock;
        lock.input_hash = chart.input_hash;
        for (const auto& d : chart.dependencies) {
            auto fail = [&](const std::string& why) { return std::format("{}: the dependency \"{}\": {}", shown, d.Key(), why); };
            if (d.repository.starts_with("file://")) {
                std::string rel = d.repository.substr(7);
                std::string at = filepath::IsAbs(rel) ? rel : filepath::Join(dir, rel).str();
                if (!isFile(filepath::Join(at, "Chart.yaml").str())) return fail(std::format("{} isn't a chart directory of the workspace", d.repository));
                if (auto e = this->lock(at, filepath::Clean(filepath::Join(shown, rel).str()).str())) return e;
                continue;
            }
            auto c = Constraint::Parse(d.version);
            if (!c) return fail(std::format("the version \"{}\" isn't a version or a version constraint", d.version));
            LockEntry entry;
            std::vector<std::string> versions;
            if (d.repository.starts_with("oci://")) {
                std::string base = d.repository;
                while (base.ends_with("/")) base.pop_back();
                entry.chart = base + "/" + d.name;
                auto ref = ociRef(entry.chart);
                if (!ref) return fail(std::format("the repository \"{}\" isn't oci://<registry>/<path>", d.repository));
                auto tags = oci::ListTags(*ref, o);
                if (auto* e = std::get_if<std::string>(&tags)) return fail(*e);
                versions = std::get<0>(tags);
                auto chosen = Highest(*c, versions);
                if (!chosen) return fail(noVersion(entry.chart, d.version, versions));
                entry.version = *chosen;
                auto m = oci::GetManifest(*ref, entry.version, o);
                if (auto* e = std::get_if<std::string>(&m)) return fail(*e);
                entry.digest = std::get<oci::Manifest>(m).digest;
            } else if (isHttp(d.repository)) {
                std::string repo = d.repository;
                while (repo.ends_with("/")) repo.pop_back();
                entry.chart = repo + "/" + d.name;
                auto index = fetchIndex(repo, tmp, o);
                if (auto* e = std::get_if<std::string>(&index)) return fail(*e);
                const auto& entries = std::get<0>(index);
                std::vector<const IndexEntry*> of;
                if (auto it = entries.find(d.name); it != entries.end()) {
                    for (const auto& e : it->second) {
                        of.push_back(&e);
                        versions.push_back(e.version);
                    }
                }
                auto chosen = Highest(*c, versions);
                if (!chosen) return fail(noVersion(entry.chart, d.version, versions));
                entry.version = *chosen;
                const IndexEntry* ie = *std::find_if(of.begin(), of.end(), [&](const IndexEntry* e) { return e->version == *chosen; });
                if (ie->urls.empty()) return fail(std::format("{}/index.yaml gives no URL of {} {}", repo, d.name, *chosen));
                const std::string file = filepath::Join(tmp, d.name + "-" + *chosen + ".tgz").str();
                if (auto e = fetch(resolveUrl(repo, ie->urls.front()), file, o)) return fail(*e);
                auto bytes = readFile(file);
                (void)gos::Remove(file);
                if (!bytes) return fail(std::format("{} can't be read", file));
                const std::string hex = hexOf(*bytes);
                std::string want = ie->digest;
                if (want.starts_with("sha256:")) want = want.substr(7);
                if (!want.empty() && want != hex) {
                    return fail(std::format("the archive of {} {} has the hash sha256:{}, but index.yaml gives sha256:{}", d.name, *chosen, hex, want));
                }
                entry.digest = "sha256:" + hex;
            } else {
                return fail(std::format("the repository \"{}\" isn't oci://, http://, https:// or file://", d.repository));
            }
            lock.dependencies[d.Key()] = std::move(entry);
        }
        // What changed against the lock file there is.
        const std::string file = filepath::Join(dir, LockFileName).str();
        const std::string shownFile = shown == "." ? std::string(LockFileName) : shown + "/" + LockFileName;
        const std::string written = WriteLock(lock);
        auto old = readFile(file);
        Lock before;
        if (old) {
            auto p = ParseLock(*old);
            if (auto* l = std::get_if<Lock>(&p)) before = *l;
        }
        for (const auto& [k, e] : lock.dependencies) {
            auto it = before.dependencies.find(k);
            if (it == before.dependencies.end()) lines.push_back(std::format("{}: + {} {}", shownFile, k, e.version));
            else if (it->second.version != e.version || it->second.digest != e.digest || it->second.chart != e.chart) {
                lines.push_back(std::format("{}: {} {} -> {}", shownFile, k, it->second.version, e.version));
            }
        }
        for (const auto& [k, e] : before.dependencies) {
            if (!lock.dependencies.contains(k)) lines.push_back(std::format("{}: - {} {}", shownFile, k, e.version));
        }
        if (old && *old == written) {
            lines.push_back(std::format("{} is unchanged", shownFile));
        } else {
            writes.emplace_back(file, written);
            lines.push_back(std::format("wrote {}", shownFile));
        }
        return std::nullopt;
    }

    static std::string noVersion(const std::string& chart, const std::string& constraint, std::vector<std::string> versions) {
        std::sort(versions.begin(), versions.end(), [](const std::string& a, const std::string& b) {
            auto x = ParseVersion(a), y = ParseVersion(b);
            if (x && y) return Compare(*x, *y) < 0;
            return a < b;
        });
        std::string list;
        for (const auto& v : versions) list += (list.empty() ? "" : ", ") + v;
        return std::format("no version of {} satisfies {}; it has {}", chart, constraint, list.empty() ? std::string("none") : list);
    }
};

}  // namespace

LockChartResult LockChart(const std::string& dir, const std::string& shown, const std::string& tmp, const download::Options& o) {
    LockChartResult r;
    Locker l{tmp, o, {}, {}, {}};
    if (auto e = l.lock(dir, shown)) {
        r.error = *e;
        return r;
    }
    // Each file replaced in one step, once every chart is resolved.
    for (const auto& [file, text] : l.writes) {
        const std::string part = file + ".tmp";
        if (auto err = gos::WriteFile(part, gopp::as_bytes(std::string_view(text)), 0644)) {
            r.error = std::format("{}: {}", file, err.Error().str());
            return r;
        }
        if (auto err = gos::Rename(part, file)) {
            r.error = std::format("{}: {}", file, err.Error().str());
            return r;
        }
    }
    r.ok = true;
    r.lines = std::move(l.lines);
    return r;
}

}  // namespace jolt::k8s
