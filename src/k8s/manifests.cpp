#include "k8s/manifests.hpp"

#include <gopp/encoding/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <functional>

namespace jolt::k8s {

namespace yaml = gopp::yaml;
namespace json = gopp::json;

namespace {

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// The lines of text, each with its line break.
std::vector<std::string_view> linesOf(std::string_view text) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t nl = text.find('\n', at);
        std::size_t end = nl == std::string_view::npos ? text.size() : nl + 1;
        out.push_back(text.substr(at, end - at));
        at = end;
    }
    return out;
}

// Whether line is the marker (--- or ...) followed by nothing or blanks.
bool isMarker(std::string_view line, std::string_view marker) {
    if (!line.starts_with(marker)) return false;
    if (line.size() == marker.size()) return true;
    char c = line[marker.size()];
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool blankLine(std::string_view line) {
    std::string_view t = trimmed(line);
    return t.empty() || t.front() == '#';
}

bool blankText(std::string_view text) {
    for (auto l : linesOf(text)) {
        if (!blankLine(l)) return false;
    }
    return true;
}

// Whether text holds nothing but white space.
bool whiteText(std::string_view text) { return text.find_first_not_of(" \t\r\n") == std::string_view::npos; }

// The number of bytes of the first n UTF-8 characters of s.
std::size_t charBytes(std::string_view s, std::size_t n) {
    std::size_t at = 0;
    while (n > 0 && at < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[at]);
        std::size_t w = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        at = std::min(s.size(), at + w);
        --n;
    }
    return at;
}

std::size_t charCount(std::string_view s) {
    std::size_t n = 0;
    for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

// "yaml: line 7: found ..." as line 7 and "found ...".
std::pair<int, std::string> splitError(const std::string& e) {
    std::string_view s = e;
    if (s.starts_with("yaml: ")) s.remove_prefix(6);
    int line = 0;
    if (s.starts_with("line ")) {
        std::string_view rest = s.substr(5);
        auto [p, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), line);
        if (ec == std::errc() && std::string_view(p, rest.data() + rest.size()).starts_with(": ")) {
            s = std::string_view(p + 2, rest.data() + rest.size());
        } else {
            line = 0;
        }
    }
    return {line, std::string(s)};
}

std::optional<std::string> parseError(std::string_view text) {
    yaml::Node n;
    if (auto err = yaml::Unmarshal(text, &n)) return err.Error().str();
    return std::nullopt;
}

}  // namespace

std::vector<Document> SplitStream(std::string_view text) {
    std::vector<Document> out;
    Document cur;
    bool open = true;     // the implicit first document, until a marker
    bool marked = false;  // a --- was seen
    int count = 0;
    int lineNo = 0;
    auto finish = [&] {
        cur.blank = blankText(cur.text);
        // Nothing but white space before the first --- is no document;
        // comments there are a comment-only document (K8S-001 S03 counts
        // it).
        if (!marked && whiteText(cur.text)) {
            cur = Document{};
            return;
        }
        cur.position = ++count;
        out.push_back(std::move(cur));
        cur = Document{};
    };
    for (auto line : linesOf(text)) {
        ++lineNo;
        if (isMarker(line, "---")) {
            if (open && (marked || !whiteText(cur.text))) finish();
            cur = Document{};
            marked = true;
            open = true;
            std::string_view rest = trimmed(line.substr(3));
            if (!rest.empty()) {
                cur.line = lineNo;
                cur.text = std::string(rest) + "\n";
            } else {
                cur.line = lineNo + 1;
            }
            continue;
        }
        if (isMarker(line, "...")) {
            if (open) finish();
            open = false;
            continue;
        }
        if (!open) {
            // After ..., directives and comments until a --- or a bare
            // document.
            if (blankLine(line) || line.starts_with("%")) continue;
            cur = Document{};
            cur.line = lineNo;
            open = true;
            marked = true;
        } else if (!marked && line.starts_with("%")) {
            continue;  // a directive before the first ---
        } else if (!marked && cur.text.empty()) {
            cur.line = lineNo;
        }
        cur.text += line;
    }
    if (open && (marked || !blankText(cur.text))) finish();
    return out;
}

std::variant<gopp::ptr<yaml::Node>, YamlError> ParseDocument(const Document& d) {
    yaml::Node n;
    if (auto err = yaml::Unmarshal(std::string_view(d.text), &n)) {
        const std::string full = err.Error().str();
        auto [line, message] = splitError(full);
        YamlError e;
        e.message = message;
        if (line <= 0) {
            e.line = d.line;
            e.column = 1;
            return e;
        }
        e.line = d.line + line - 1;
        // The column: the fewest characters of the line that, after the
        // lines before it, give the same error.
        auto lines = linesOf(d.text);
        std::string prefix;
        for (int k = 0; k + 1 < line && k < static_cast<int>(lines.size()); ++k) prefix += lines[static_cast<std::size_t>(k)];
        std::string_view at = line - 1 < static_cast<int>(lines.size()) ? lines[static_cast<std::size_t>(line - 1)] : std::string_view();
        while (!at.empty() && (at.back() == '\n' || at.back() == '\r')) at.remove_suffix(1);
        const std::size_t chars = std::min<std::size_t>(charCount(at), 400);
        for (std::size_t k = 1; k <= chars; ++k) {
            auto e2 = parseError(prefix + std::string(at.substr(0, charBytes(at, k))));
            if (e2 && *e2 == full) {
                e.column = static_cast<int>(k);
                break;
            }
        }
        if (e.column == 0) {
            std::size_t first = at.find_first_not_of(" \t");
            e.column = first == std::string_view::npos ? 1 : static_cast<int>(charCount(at.substr(0, first))) + 1;
        }
        return e;
    }
    if (n.Kind == 0 || n.Content.empty()) return gopp::ptr<yaml::Node>();
    if (n.Kind == yaml::DocumentNode) return n.Content[0];
    return gopp::make_ptr<yaml::Node>(n);
}

std::string FirstLine(const Document& d) {
    for (auto l : linesOf(d.text)) {
        if (!blankLine(l)) return std::string(trimmed(l));
    }
    return {};
}

std::string Object::Label() const { return ns.empty() ? std::format("{} {}", kind, name) : std::format("{} {}/{}", kind, ns, name); }

const yaml::Node* Get(const yaml::Node* m, std::string_view key) {
    if (!m) return nullptr;
    while (m->Kind == yaml::AliasNode && m->Alias) m = m->Alias.get();
    if (m->Kind != yaml::MappingNode) return nullptr;
    for (std::size_t k = 0; k + 1 < m->Content.size(); k += 2) {
        const yaml::Node* kn = m->Content[k].get();
        if (kn->Kind == yaml::ScalarNode && kn->Value.view() == key) {
            const yaml::Node* v = m->Content[k + 1].get();
            while (v->Kind == yaml::AliasNode && v->Alias) v = v->Alias.get();
            return v;
        }
    }
    return nullptr;
}

namespace {

// A scalar's string value, if it is a non-empty string.
std::optional<std::string> nonEmptyString(const yaml::Node* n) {
    if (!n || n->Kind != yaml::ScalarNode || n->ShortTag().view() != "!!str" || n->Value.empty()) return std::nullopt;
    return n->Value.str();
}

}  // namespace

std::variant<std::vector<Object>, std::string> ReadObjects(std::string_view text, const std::string& source) {
    std::vector<Object> out;
    for (auto& d : SplitStream(text)) {
        if (d.blank) continue;
        auto where = [&](const std::string& problem) {
            return std::format("{}: document {} (\"{}\"): {}", source, d.position, FirstLine(d), problem);
        };
        auto parsed = ParseDocument(d);
        if (auto* e = std::get_if<YamlError>(&parsed)) {
            return where(std::format("it isn't valid YAML: line {}, column {}: {}", e->line, e->column, e->message));
        }
        gopp::ptr<yaml::Node> root = std::get<gopp::ptr<yaml::Node>>(parsed);
        if (!root) continue;  // nothing but a null
        while (root->Kind == yaml::AliasNode && root->Alias) root = root->Alias;
        if (root->Kind != yaml::MappingNode) return where("it isn't a mapping: a Kubernetes object is a mapping with apiVersion, kind and metadata.name");
        Object o;
        std::string problem;
        auto field = [&](const yaml::Node* m, std::string_view key, const std::string& name) -> std::string {
            const yaml::Node* n = Get(m, key);
            if (!n) {
                problem = std::format("it has no {}: a Kubernetes object sets apiVersion, kind and metadata.name", name);
                return {};
            }
            auto s = nonEmptyString(n);
            if (!s) {
                problem = std::format("its {} isn't a non-empty string", name);
                return {};
            }
            return *s;
        };
        const std::string api = field(root.get(), "apiVersion", "apiVersion");
        if (!problem.empty()) return where(problem);
        const std::string kind = field(root.get(), "kind", "kind");
        if (!problem.empty()) return where(problem);
        const yaml::Node* meta = Get(root.get(), "metadata");
        if (!meta) return where("it has no metadata.name: a Kubernetes object sets apiVersion, kind and metadata.name");
        const std::string name = field(meta, "name", "metadata.name");
        if (!problem.empty()) return where(problem);
        o.api_version = api;
        o.kind = kind;
        o.name = name;
        if (o.kind == "List" || (o.kind.ends_with("List") && Get(root.get(), "items"))) {
            return where(std::format("it is a {}, which Jolt doesn't split: write each of its items as a document of its own", o.kind));
        }
        if (auto ns = nonEmptyString(Get(meta, "namespace"))) o.ns = *ns;
        o.root = root;
        o.source = source;
        o.position = d.position;
        o.doc = std::move(d);
        out.push_back(std::move(o));
    }
    return out;
}

std::string WriteStream(const std::vector<Object>& objects) {
    std::string out;
    for (const auto& o : objects) {
        out += "---\n";
        out += o.doc.text;
        if (!o.doc.text.empty() && !o.doc.text.ends_with('\n')) out += "\n";
    }
    return out;
}

std::string WriteSources(const std::vector<Object>& objects) {
    std::string out;
    for (const auto& o : objects) out += std::format("{}\t{}\n", o.position, o.source);
    return out;
}

std::vector<std::pair<std::string, int>> ReadSources(std::string_view text) {
    std::vector<std::pair<std::string, int>> out;
    for (auto l : linesOf(text)) {
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.remove_suffix(1);
        auto tab = l.find('\t');
        if (tab == std::string_view::npos) continue;
        int pos = 0;
        std::from_chars(l.data(), l.data() + tab, pos);
        out.emplace_back(std::string(l.substr(tab + 1)), pos);
    }
    return out;
}

// ---- Image pinning (K8S-004)

std::string RepositoryOf(const std::string& ref) {
    std::string r = ref.substr(0, ref.find('@'));
    std::size_t slash = r.rfind('/');
    std::size_t colon = r.rfind(':');
    if (colon != std::string::npos && (slash == std::string::npos || colon > slash)) r.resize(colon);
    return r;
}

std::string TagOf(const std::string& ref) {
    std::string r = ref.substr(0, ref.find('@'));
    std::size_t slash = r.rfind('/');
    std::size_t colon = r.rfind(':');
    if (colon != std::string::npos && (slash == std::string::npos || colon > slash)) return r.substr(colon + 1);
    return {};
}

namespace {

// The path of the pod spec of a built-in workload kind, or nothing.
std::optional<std::vector<std::string>> podSpecPath(const Object& o) {
    const std::string group = o.api_version.find('/') == std::string::npos ? std::string() : o.api_version.substr(0, o.api_version.find('/'));
    const bool core = group.empty(), apps = group == "apps" || group == "extensions", batch = group == "batch";
    if (core && o.kind == "Pod") return std::vector<std::string>{"spec"};
    if (core && o.kind == "PodTemplate") return std::vector<std::string>{"template", "spec"};
    if ((core && o.kind == "ReplicationController") || (apps && (o.kind == "Deployment" || o.kind == "ReplicaSet" || o.kind == "StatefulSet" || o.kind == "DaemonSet")) ||
        (batch && o.kind == "Job")) {
        return std::vector<std::string>{"spec", "template", "spec"};
    }
    if (batch && o.kind == "CronJob") return std::vector<std::string>{"spec", "jobTemplate", "spec", "template", "spec"};
    return std::nullopt;
}

// The byte offset of a node's line and column in text.
std::optional<std::size_t> offsetOf(std::string_view text, int line, int column) {
    std::size_t at = 0;
    for (int l = 1; l < line; ++l) {
        std::size_t nl = text.find('\n', at);
        if (nl == std::string_view::npos) return std::nullopt;
        at = nl + 1;
    }
    std::size_t nl = text.find('\n', at);
    std::string_view rest = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
    return at + charBytes(rest, static_cast<std::size_t>(std::max(0, column - 1)));
}

// The end of the scalar starting at start in text, written in style.
std::optional<std::size_t> scalarEnd(std::string_view text, std::size_t start, const yaml::Node& n) {
    if (start >= text.size()) return std::nullopt;
    if (n.Style & yaml::DoubleQuotedStyle) {
        if (text[start] != '"') return std::nullopt;
        for (std::size_t k = start + 1; k < text.size(); ++k) {
            if (text[k] == '\\') {
                ++k;
                continue;
            }
            if (text[k] == '"') return k + 1;
        }
        return std::nullopt;
    }
    if (n.Style & yaml::SingleQuotedStyle) {
        if (text[start] != '\'') return std::nullopt;
        for (std::size_t k = start + 1; k < text.size(); ++k) {
            if (text[k] != '\'') continue;
            if (k + 1 < text.size() && text[k + 1] == '\'') {
                ++k;
                continue;
            }
            return k + 1;
        }
        return std::nullopt;
    }
    if (n.Style & (yaml::LiteralStyle | yaml::FoldedStyle)) return std::nullopt;
    std::size_t k = start;
    while (k < text.size() && text[k] != '\n' && text[k] != '\r' && text[k] != ',' && text[k] != ']' && text[k] != '}') {
        if ((text[k] == ' ' || text[k] == '\t') && k + 1 < text.size() && text[k + 1] == '#') break;
        ++k;
    }
    while (k > start && (text[k - 1] == ' ' || text[k - 1] == '\t')) --k;
    // A plain scalar on one line only.
    if (text.substr(start, k - start) != n.Value.view()) return std::nullopt;
    return k;
}

std::string quoted(const std::string& v, const yaml::Node& n) {
    if (n.Style & yaml::DoubleQuotedStyle) return "\"" + v + "\"";
    if (n.Style & yaml::SingleQuotedStyle) return "'" + v + "'";
    return v;
}

}  // namespace

std::variant<Pinned, std::string> PinImages(const std::vector<Object>& objects, const std::vector<Image>& images,
                                            const std::map<std::string, std::string>& repositories) {
    Pinned out;
    for (const auto& o : objects) {
        Object edited = o;
        auto specPath = podSpecPath(o);
        if (!specPath) {
            out.objects.push_back(std::move(edited));
            continue;
        }
        const yaml::Node* spec = o.root.get();
        std::string base;
        for (const auto& p : *specPath) {
            spec = Get(spec, p);
            base += (base.empty() ? "" : ".") + p;
        }
        struct Edit {
            std::size_t start, end;
            std::string text;
        };
        std::vector<Edit> edits;
        for (const char* list : {"containers", "initContainers", "ephemeralContainers"}) {
            const yaml::Node* seq = Get(spec, list);
            if (!seq || seq->Kind != yaml::SequenceNode) continue;
            for (std::size_t i = 0; i < seq->Content.size(); ++i) {
                const yaml::Node* image = Get(seq->Content[i].get(), "image");
                if (!image || image->Kind != yaml::ScalarNode) continue;
                const std::string value = image->Value.str();
                const std::string path = std::format("{}.{}[{}].image", base, list, i);
                if (value.find("@sha256:") != std::string::npos) continue;
                const Image* matched = nullptr;
                for (const auto& img : images) {
                    if (std::find(img.refs.begin(), img.refs.end(), value) != img.refs.end()) {
                        matched = &img;
                        break;
                    }
                }
                if (!matched) {
                    out.unpinned.push_back(Unpinned{value, o.Label(), path});
                    continue;
                }
                std::string repo;
                if (auto r = repositories.find(value); r != repositories.end()) repo = r->second;
                else repo = matched->pulled ? matched->image : RepositoryOf(value);
                const std::string tag = TagOf(value);
                const std::string pinned = tag.empty() ? std::format("{}@{}", repo, matched->digest) : std::format("{}:{}@{}", repo, tag, matched->digest);
                auto start = offsetOf(o.doc.text, image->Line, image->Column);
                std::optional<std::size_t> end = start ? scalarEnd(o.doc.text, *start, *image) : std::nullopt;
                if (!end) {
                    return std::format("{}: document {} ({}): the image \"{}\" at {} isn't written on one line as a plain or quoted scalar, so it can't "
                                       "be pinned in place",
                                       o.source, o.position, o.Label(), value, path);
                }
                edits.push_back(Edit{*start, *end, quoted(pinned, *image)});
            }
        }
        if (!edits.empty()) {
            std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start > b.start; });
            for (const auto& e : edits) edited.doc.text.replace(e.start, e.end - e.start, e.text);
            auto parsed = ParseDocument(edited.doc);
            if (auto* e = std::get_if<YamlError>(&parsed)) {
                return std::format("{}: document {} ({}): pinning its images gave YAML that isn't valid: line {}: {}", o.source, o.position, o.Label(), e->line,
                                   e->message);
            }
            edited.root = std::get<gopp::ptr<yaml::Node>>(parsed);
        }
        out.objects.push_back(std::move(edited));
    }
    return out;
}

// ---- Validation (K8S-006)

namespace {

// A YAML node as JSON: a CustomResourceDefinition's schema.
json::Value toJson(const yaml::Node* n, int depth = 0) {
    if (!n || depth > 200) return json::Value();
    while (n->Kind == yaml::AliasNode && n->Alias) n = n->Alias.get();
    if (n->Kind == yaml::MappingNode) {
        json::Value::object o;
        for (std::size_t k = 0; k + 1 < n->Content.size(); k += 2) o[n->Content[k]->Value] = toJson(n->Content[k + 1].get(), depth + 1);
        return json::Value(std::move(o));
    }
    if (n->Kind == yaml::SequenceNode) {
        json::Value::array a;
        for (const auto& c : n->Content) a.push_back(toJson(c.get(), depth + 1));
        return json::Value(std::move(a));
    }
    if (n->Kind != yaml::ScalarNode) return json::Value();
    const std::string tag = n->ShortTag().str();
    if (tag == "!!null") return json::Value();
    if (tag == "!!bool") return json::Value(n->Value.view() == "true" || n->Value.view() == "True" || n->Value.view() == "TRUE");
    if (tag == "!!int" || tag == "!!float") {
        double d = 0;
        std::string v = n->Value.str();
        std::from_chars(v.data(), v.data() + v.size(), d);
        return json::Value(d);
    }
    return json::Value(n->Value.view());
}

const json::Value* member(const json::Value& v, std::string_view key) {
    if (!v.IsObject()) return nullptr;
    auto it = v.AsObject().find(key);
    return it == v.AsObject().end() ? nullptr : &it->second;
}

bool flag(const json::Value& v, std::string_view key) {
    const json::Value* m = member(v, key);
    return m && m->IsBool() && m->AsBool();
}

std::string str(const json::Value* v) { return v && v->IsString() ? v->AsString().str() : std::string(); }

std::string groupOf(const std::string& api) { return api.find('/') == std::string::npos ? std::string() : api.substr(0, api.find('/')); }
std::string versionOf(const std::string& api) { return api.find('/') == std::string::npos ? api : api.substr(api.find('/') + 1); }

}  // namespace

struct Schemas::Impl {
    std::map<std::string, json::Value> defs;  // components.schemas by name
    std::map<std::string, std::string> gvk;   // group/version/kind -> name
    std::map<std::string, json::Value> crds;  // group/version/kind -> openAPIV3Schema
};

Schemas::Schemas() : impl_(std::make_unique<Impl>()) {}
Schemas::~Schemas() = default;
Schemas::Schemas(Schemas&&) noexcept = default;
Schemas& Schemas::operator=(Schemas&&) noexcept = default;

std::optional<std::string> Schemas::AddOpenApi(std::string_view text) {
    json::Value v;
    if (auto err = json::Unmarshal(text, &v)) return std::format("it isn't valid JSON: {}", err.Error().str());
    const json::Value* comps = member(v, "components");
    const json::Value* schemas = comps ? member(*comps, "schemas") : nullptr;
    if (!schemas || !schemas->IsObject()) return std::string("it isn't an OpenAPI v3 document: it has no components.schemas");
    for (const auto& [name, s] : schemas->AsObject()) {
        if (const json::Value* g = member(s, "x-kubernetes-group-version-kind"); g && g->IsArray()) {
            for (const auto& e : g->AsArray()) {
                std::string key = std::format("{}/{}/{}", str(member(e, "group")), str(member(e, "version")), str(member(e, "kind")));
                impl_->gvk.try_emplace(key, name.str());
            }
        }
        impl_->defs[name.str()] = s;
    }
    return std::nullopt;
}

bool Schemas::IsCrd(const Object& o) { return o.kind == "CustomResourceDefinition" && groupOf(o.api_version) == "apiextensions.k8s.io"; }

std::optional<std::string> Schemas::AddCrd(const yaml::Node* root) {
    const yaml::Node* spec = Get(root, "spec");
    const yaml::Node* group = Get(spec, "group");
    const yaml::Node* kind = Get(Get(spec, "names"), "kind");
    const yaml::Node* versions = Get(spec, "versions");
    if (!group || !kind || !versions || versions->Kind != yaml::SequenceNode) {
        return std::string("it isn't a CustomResourceDefinition with spec.group, spec.names.kind and spec.versions");
    }
    for (const auto& v : versions->Content) {
        const yaml::Node* name = Get(v.get(), "name");
        const yaml::Node* served = Get(v.get(), "served");
        if (!name || (served && served->Value.view() == "false")) continue;
        const yaml::Node* schema = Get(Get(v.get(), "schema"), "openAPIV3Schema");
        if (!schema) continue;
        impl_->crds[std::format("{}/{}/{}", group->Value.str(), name->Value.str(), kind->Value.str())] = toJson(schema);
    }
    return std::nullopt;
}

bool Schemas::Has(const std::string& api, const std::string& kind) const {
    const std::string key = std::format("{}/{}/{}", groupOf(api), versionOf(api), kind);
    return impl_->crds.contains(key) || impl_->gvk.contains(key);
}

bool IsAllowEntry(const std::string& entry) {
    std::vector<std::string> parts;
    for (std::size_t at = 0;;) {
        std::size_t s = entry.find('/', at);
        parts.push_back(entry.substr(at, s == std::string::npos ? std::string::npos : s - at));
        if (s == std::string::npos) break;
        at = s + 1;
    }
    if (parts.size() != 2 && parts.size() != 3) return false;
    for (const auto& p : parts) {
        if (p.empty() || p.find_first_of(" \t*") != std::string::npos) {
            if (!(p == "*" && &p == &parts.back())) return false;
        }
    }
    return true;
}

namespace {

// Whether text is a Kubernetes quantity: a signed decimal number and a
// suffix, binary (Ki to Ei), decimal (n, u, m, k, M to E) or an exponent
// (e3, E-2), as resource.Quantity parses it.
bool isQuantity(std::string_view t) {
    std::size_t k = 0;
    if (k < t.size() && (t[k] == '+' || t[k] == '-')) ++k;
    std::size_t digits = 0, dots = 0;
    for (; k < t.size() && (std::isdigit(static_cast<unsigned char>(t[k])) || t[k] == '.'); ++k) {
        if (t[k] == '.') ++dots;
        else ++digits;
    }
    if (digits == 0 || dots > 1) return false;
    const std::string_view suffix = t.substr(k);
    for (const char* s : {"", "Ki", "Mi", "Gi", "Ti", "Pi", "Ei", "n", "u", "m", "k", "M", "G", "T", "P", "E"}) {
        if (suffix == s) return true;
    }
    if (suffix.size() >= 2 && (suffix[0] == 'e' || suffix[0] == 'E')) {
        std::size_t j = 1;
        if (suffix[j] == '+' || suffix[j] == '-') ++j;
        if (j >= suffix.size()) return false;
        for (; j < suffix.size(); ++j) {
            if (!std::isdigit(static_cast<unsigned char>(suffix[j]))) return false;
        }
        return true;
    }
    return false;
}

class Validator {
public:
    Validator(const Schemas::Impl& s, bool strict) : s_(s), strict_(strict) {}

    void Check(const yaml::Node* n, const json::Value& schema, const std::string& path, int depth = 0) {
        if (depth > 100) return;
        std::string name;
        const json::Value& sc = resolve(schema, name);
        while (n && n->Kind == yaml::AliasNode && n->Alias) n = n->Alias.get();
        if (!n) return;
        // A null is an unset field, as the API server reads it.
        if (n->Kind == yaml::ScalarNode && n->ShortTag().view() == "!!null") return;
        if (const json::Value* all = member(sc, "allOf"); all && all->IsArray()) {
            for (const auto& a : all->AsArray()) Check(n, a, path, depth + 1);
        }
        for (const char* alt : {"oneOf", "anyOf"}) {
            const json::Value* alts = member(sc, alt);
            if (!alts || !alts->IsArray() || alts->AsArray().empty()) continue;
            bool any = false;
            for (const auto& a : alts->AsArray()) {
                Validator v(s_, strict_);
                v.Check(n, a, path, depth + 1);
                if (v.errors.empty()) {
                    any = true;
                    break;
                }
            }
            if (!any) add(path, std::format("expected {}, got {}", altsText(alts->AsArray()), what(n)));
        }
        const std::string type = str(member(sc, "type"));
        const std::string format = str(member(sc, "format"));
        const bool intOrString = flag(sc, "x-kubernetes-int-or-string") || format == "int-or-string" || name == "io.k8s.apimachinery.pkg.util.intstr.IntOrString";
        const bool quantity = format == "quantity" || name == "io.k8s.apimachinery.pkg.api.resource.Quantity";
        const bool preserve = flag(sc, "x-kubernetes-preserve-unknown-fields");
        if (intOrString) {
            if (!isScalar(n, "!!int") && !isScalar(n, "!!str")) add(path, std::format("expected an integer or a string, got {}", what(n)));
            return;
        }
        if (quantity) {
            if (!isScalar(n, "!!int") && !isScalar(n, "!!float") && !(isScalar(n, "!!str") && isQuantity(n->Value.view()))) {
                add(path, std::format("expected a quantity, as 500m or 1Gi, got {}", what(n)));
            }
            return;
        }
        if (const json::Value* e = member(sc, "enum"); e && e->IsArray() && n->Kind == yaml::ScalarNode) {
            bool found = false;
            std::string listed;
            for (const auto& x : e->AsArray()) {
                if (x.IsString()) {
                    listed += (listed.empty() ? "" : ", ") + std::format("\"{}\"", x.AsString().str());
                    found = found || x.AsString().view() == n->Value.view();
                }
            }
            if (!found && !listed.empty()) add(path, std::format("expected one of {}, got \"{}\"", listed, n->Value.str()));
        }
        const json::Value* props = member(sc, "properties");
        if (type == "object" || (type.empty() && props)) {
            if (n->Kind != yaml::MappingNode) {
                add(path, std::format("expected an object, got {}", what(n)));
                return;
            }
            const json::Value* extra = member(sc, "additionalProperties");
            std::set<std::string> seen;
            for (std::size_t k = 0; k + 1 < n->Content.size(); k += 2) {
                const std::string key = n->Content[k]->Value.str();
                seen.insert(key);
                const std::string at = path.empty() ? key : path + "." + key;
                if (const json::Value* p = props ? member(*props, key) : nullptr) {
                    Check(n->Content[k + 1].get(), *p, at, depth + 1);
                } else if (extra && extra->IsObject()) {
                    Check(n->Content[k + 1].get(), *extra, at, depth + 1);
                } else if ((extra && extra->IsBool() && extra->AsBool()) || preserve || !props) {
                    // any field
                } else if (strict_) {
                    add(at, "a field the schema doesn't define");
                }
            }
            if (const json::Value* req = member(sc, "required"); req && req->IsArray()) {
                for (const auto& r : req->AsArray()) {
                    if (r.IsString() && !seen.contains(r.AsString().str())) {
                        add(path.empty() ? r.AsString().str() : path + "." + r.AsString().str(), "a required field that is missing");
                    }
                }
            }
            return;
        }
        if (type == "array") {
            if (n->Kind != yaml::SequenceNode) {
                add(path, std::format("expected an array, got {}", what(n)));
                return;
            }
            if (const json::Value* items = member(sc, "items")) {
                for (std::size_t i = 0; i < n->Content.size(); ++i) Check(n->Content[i].get(), *items, std::format("{}[{}]", path, i), depth + 1);
            }
            return;
        }
        if (type == "string" && !isScalar(n, "!!str")) add(path, std::format("expected a string, got {}", what(n)));
        if (type == "integer" && !isScalar(n, "!!int")) add(path, std::format("expected an integer, got {}", what(n)));
        if (type == "number" && !isScalar(n, "!!int") && !isScalar(n, "!!float")) add(path, std::format("expected a number, got {}", what(n)));
        if (type == "boolean" && !isScalar(n, "!!bool")) add(path, std::format("expected a boolean, got {}", what(n)));
    }

    std::vector<std::pair<std::string, std::string>> errors;  // path, message

private:
    const json::Value& resolve(const json::Value& schema, std::string& name) {
        const json::Value* s = &schema;
        for (int k = 0; k < 32; ++k) {
            std::string ref = str(member(*s, "$ref"));
            if (ref.empty()) {
                // allOf: [{$ref}] without a type of its own is the ref.
                const json::Value* all = member(*s, "allOf");
                if (all && all->IsArray() && all->AsArray().size() == 1 && !member(*s, "type") && !member(*s, "properties")) {
                    s = &all->AsArray()[0];
                    continue;
                }
                return *s;
            }
            const std::string prefix = "#/components/schemas/";
            if (!ref.starts_with(prefix)) return empty_;
            name = ref.substr(prefix.size());
            auto it = s_.defs.find(name);
            if (it == s_.defs.end()) return empty_;
            s = &it->second;
        }
        return *s;
    }
    static bool isScalar(const yaml::Node* n, std::string_view tag) { return n->Kind == yaml::ScalarNode && n->ShortTag().view() == tag; }
    static std::string what(const yaml::Node* n) {
        if (n->Kind == yaml::MappingNode) return "an object";
        if (n->Kind == yaml::SequenceNode) return "an array";
        const std::string tag = n->ShortTag().str();
        if (tag == "!!int") return std::format("the integer {}", n->Value.str());
        if (tag == "!!float") return std::format("the number {}", n->Value.str());
        if (tag == "!!bool") return std::format("the boolean {}", n->Value.str());
        return std::format("the string \"{}\"", n->Value.str());
    }
    static std::string altsText(const json::Value::array& alts) {
        std::string s;
        for (const auto& a : alts) {
            std::string t = str(member(a, "type"));
            if (t.empty()) continue;
            s += (s.empty() ? "" : " or ") + (t == "integer" ? std::string("an integer") : t == "array" || t == "object" ? "an " + t : "a " + t);
        }
        return s.empty() ? std::string("a value its schema allows") : s;
    }
    void add(const std::string& path, std::string message) { errors.emplace_back(path, std::move(message)); }

    const Schemas::Impl& s_;
    bool strict_;
    json::Value empty_;
};

}  // namespace

std::vector<std::string> Validate(const std::vector<Object>& objects, const Schemas& schemas, bool strict, const std::vector<std::string>& allow_unknown) {
    std::vector<std::string> out;
    const Schemas::Impl& s = *schemas.impl_;
    auto where = [](const Object& o) { return std::format("{}: document {} ({})", o.source, o.position, o.Label()); };
    for (const auto& o : objects) {
        if (std::find(allow_unknown.begin(), allow_unknown.end(), o.api_version + "/" + o.kind) != allow_unknown.end() ||
            std::find(allow_unknown.begin(), allow_unknown.end(), o.api_version + "/*") != allow_unknown.end()) {
            continue;
        }
        const std::string key = std::format("{}/{}/{}", groupOf(o.api_version), versionOf(o.api_version), o.kind);
        const json::Value* schema = nullptr;
        json::Value ref;
        if (auto c = s.crds.find(key); c != s.crds.end()) {
            schema = &c->second;
        } else if (auto g = s.gvk.find(key); g != s.gvk.end()) {
            json::Value::object r;
            r["$ref"] = json::Value(std::string_view("#/components/schemas/" + g->second));
            ref = json::Value(std::move(r));
            schema = &ref;
        }
        if (!schema) {
            out.push_back(std::format("{}: no schema or CRD defines {} {}: give the schemas of its API group, its CustomResourceDefinition in crds, "
                                      "or allow it with allow_unknown",
                                      where(o), o.api_version, o.kind));
            continue;
        }
        Validator v(s, strict);
        v.Check(o.root.get(), *schema, "");
        for (const auto& [path, message] : v.errors) out.push_back(std::format("{}: {}: {}", where(o), path.empty() ? "the object" : path, message));
    }
    // Two objects with the same identity (rule 4).
    std::map<std::string, const Object*> seen;
    for (const auto& o : objects) {
        const std::string key = std::format("{}\x1f{}\x1f{}\x1f{}", groupOf(o.api_version), o.kind, o.ns, o.name);
        auto [it, first] = seen.emplace(key, &o);
        if (first) continue;
        const Object& a = *it->second;
        const std::string docs = a.source == o.source ? std::format("{}: documents {} and {}", o.source, a.position, o.position)
                                                      : std::format("{}: document {} and {}: document {}", a.source, a.position, o.source, o.position);
        out.push_back(std::format("{} are both {}: two objects with the same API group, kind, namespace and name", docs, o.Label()));
    }
    return out;
}

}  // namespace jolt::k8s
