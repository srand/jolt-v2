#include "sbom/sbom.hpp"

#include <gopp/crypto/sha1.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/crypto/sha512.hpp>
#include <gopp/encoding/json.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace jolt::sbom {

namespace {

using cxx::FieldDecl;
using dsl::ValueType;
namespace json = gopp::json;

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl f;
    f.name = std::move(name);
    f.type = std::move(type);
    f.allowed = std::move(allowed);
    f.required = required;
    return f;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

const std::vector<FieldDecl> sbomFields = {
    field("format", ValueType::EnumOf({"cyclonedx", "spdx"})),
};

const std::vector<FieldDecl> licenseFields = {
    field("files", ValueType::MapOf(ValueType::Of(ValueType::Kind::path))),
    field("sha256", ValueType::MapOf(str())),
    field("license", ValueType::Optional(str())),
};

template <std::size_t N>
std::string hexOf(const std::array<gopp::byte, N>& sum) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(N * 2);
    for (auto b : sum) {
        out += digits[static_cast<unsigned>(b) >> 4];
        out += digits[static_cast<unsigned>(b) & 15];
    }
    return out;
}

bool isHex64(std::string_view s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool idChar(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.'; }

bool isIdString(std::string_view s) { return !s.empty() && std::all_of(s.begin(), s.end(), idChar); }

// ---- JSON output, with members in the order written

struct Writer {
    std::string out;
    int depth = 0;
    std::vector<bool> first{true};

    void indent() {
        out += '\n';
        out.append(static_cast<std::size_t>(depth) * 2, ' ');
    }
    void item() {
        if (!first.back()) out += ',';
        first.back() = false;
        indent();
    }
    void str(std::string_view s) {
        out += '"';
        for (unsigned char c : s) {
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) out += std::format("\\u{:04x}", c);
                else out += static_cast<char>(c);
            }
        }
        out += '"';
    }
    void key(std::string_view k) {
        item();
        str(k);
        out += ": ";
    }
    void push(char c) {
        out += c;
        ++depth;
        first.push_back(true);
    }
    void pop(char c) {
        --depth;
        const bool empty = first.back();
        first.pop_back();
        if (!empty) indent();
        out += c;
    }
    void objectStart() { push('{'); }
    void objectEnd() { pop('}'); }
    void arrayStart() { push('['); }
    void arrayEnd() { pop(']'); }
    void member(std::string_view k, std::string_view v) {
        key(k);
        str(v);
    }
    void member(std::string_view k, int v) {
        key(k);
        out += std::to_string(v);
    }
    void memberBool(std::string_view k, bool v) {
        key(k);
        out += v ? "true" : "false";
    }
    void element(std::string_view v) {
        item();
        str(v);
    }
};

// ---- the SPDX license expression grammar (SPDX 2.3 Annex D)

struct Token {
    std::string text;
    std::size_t pos = 0;
};

struct ExprParser {
    std::vector<Token> tokens;
    std::size_t at = 0;
    std::size_t end = 0;
    std::optional<ExpressionError> error;

    static bool isOp(const std::string& t, std::string_view op) {
        std::string lower;
        for (char c : op) lower += static_cast<char>(c - 'A' + 'a');
        return t == op || t == lower;
    }
    static bool anyOp(const std::string& t) { return isOp(t, "AND") || isOp(t, "OR") || isOp(t, "WITH"); }

    bool fail(std::size_t pos, std::string message) {
        if (!error) error = ExpressionError{pos, std::move(message)};
        return false;
    }
    const Token* peek() const { return at < tokens.size() ? &tokens[at] : nullptr; }

    bool simple() {
        const Token* t = peek();
        if (!t) return fail(end, "the expression ends where a license identifier is expected");
        if (t->text == "(" || t->text == ")" || anyOp(t->text)) return fail(t->pos, std::format("\"{}\" where a license identifier is expected", t->text));
        std::string_view w = t->text;
        bool ok;
        if (w.starts_with("DocumentRef-") || w.starts_with("LicenseRef-")) {
            if (w.starts_with("DocumentRef-")) {
                auto colon = w.find(':');
                ok = colon != std::string_view::npos && isIdString(w.substr(12, colon - 12));
                w = ok ? w.substr(colon + 1) : w;
                ok = ok && w.starts_with("LicenseRef-");
            } else {
                ok = true;
            }
            ok = ok && isIdString(w.substr(11));
        } else {
            if (w.ends_with("+")) w.remove_suffix(1);
            ok = isIdString(w);
        }
        if (!ok) return fail(t->pos, std::format("\"{}\" isn't a license identifier or a LicenseRef- reference", t->text));
        ++at;
        return true;
    }
    bool withExpr() {
        const Token* t = peek();
        if (t && t->text == "(") {
            ++at;
            if (!orExpr()) return false;
            const Token* c = peek();
            if (!c) return fail(end, "the expression ends where \")\" is expected");
            if (c->text != ")") return fail(c->pos, std::format("\"{}\" where \")\" is expected", c->text));
            ++at;
            return true;
        }
        if (!simple()) return false;
        if (const Token* w = peek(); w && isOp(w->text, "WITH")) {
            ++at;
            const Token* x = peek();
            if (!x) return fail(end, "the expression ends where a license exception identifier is expected");
            if (!isIdString(x->text) || anyOp(x->text)) return fail(x->pos, std::format("\"{}\" where a license exception identifier is expected", x->text));
            ++at;
        }
        return true;
    }
    bool andExpr() {
        if (!withExpr()) return false;
        while (const Token* t = peek()) {
            if (!isOp(t->text, "AND")) break;
            ++at;
            if (!withExpr()) return false;
        }
        return true;
    }
    bool orExpr() {
        if (!andExpr()) return false;
        while (const Token* t = peek()) {
            if (!isOp(t->text, "OR")) break;
            ++at;
            if (!andExpr()) return false;
        }
        return true;
    }
};

// ---- the graph's output

std::string spdxAlg(const std::string& alg) {
    std::string out;
    for (char c : alg) {
        if (c != '-') out += c;
    }
    return out;
}

const char* edgeType(Edge::Kind k) {
    switch (k) {
    case Edge::Kind::runtime: return "DEPENDS_ON";
    case Edge::Kind::tool: return "BUILD_TOOL_OF";
    case Edge::Kind::dev: return "DEV_DEPENDENCY_OF";
    }
    return "DEPENDS_ON";
}

std::string fileRef(const Component& c, const LicensedFile& f) { return c.ref + "/" + f.name; }

void cdxComponent(Writer& w, const Component& c, std::optional<bool> build) {
    w.objectStart();
    w.member("type", c.type);
    w.member("bom-ref", c.ref);
    w.member("name", c.name);
    if (!c.version.empty()) w.member("version", c.version);
    if (build) w.member("scope", *build ? "excluded" : "required");
    if (!c.hashes.empty()) {
        w.key("hashes");
        w.arrayStart();
        for (const auto& h : c.hashes) {
            w.item();
            w.objectStart();
            w.member("alg", h.alg);
            w.member("content", h.hex);
            w.objectEnd();
        }
        w.arrayEnd();
    }
    if (c.type != "file") {
        w.key("licenses");
        w.arrayStart();
        w.item();
        w.objectStart();
        if (c.license && !CheckExpression(*c.license)) {
            w.member("expression", *c.license);
        } else {
            w.key("license");
            w.objectStart();
            w.member("name", c.license ? *c.license : std::string("NOASSERTION"));
            w.objectEnd();
        }
        w.objectEnd();
        w.arrayEnd();
    }
    if (!c.purl.empty()) w.member("purl", c.purl);
    if (!c.distribution_url.empty()) {
        w.key("externalReferences");
        w.arrayStart();
        w.item();
        w.objectStart();
        w.member("type", "distribution");
        w.member("url", c.distribution_url);
        if (!c.distribution_sha256.empty()) {
            w.key("hashes");
            w.arrayStart();
            w.item();
            w.objectStart();
            w.member("alg", "SHA-256");
            w.member("content", c.distribution_sha256);
            w.objectEnd();
            w.arrayEnd();
        }
        w.objectEnd();
        w.arrayEnd();
    }
    if (!c.properties.empty()) {
        w.key("properties");
        w.arrayStart();
        for (const auto& [k, v] : c.properties) {
            w.item();
            w.objectStart();
            w.member("name", k);
            w.member("value", v);
            w.objectEnd();
        }
        w.arrayEnd();
    }
    if (!c.files.empty()) {
        w.key("components");
        w.arrayStart();
        std::vector<LicensedFile> files = c.files;
        std::sort(files.begin(), files.end(), [&](const LicensedFile& a, const LicensedFile& b) { return fileRef(c, a) < fileRef(c, b); });
        for (const auto& f : files) {
            Component fc;
            fc.type = "file";
            fc.ref = fileRef(c, f);
            fc.name = f.name;
            fc.hashes = {Hash{"SHA-256", f.sha256}};
            w.item();
            cdxComponent(w, fc, std::nullopt);
        }
        w.arrayEnd();
    }
    w.objectEnd();
}

std::string cdxText(const Graph& g, const std::string& serial) {
    const auto build = BuildTime(g);
    std::vector<const Component*> comps;
    for (const auto& c : g.components) comps.push_back(&c);
    std::sort(comps.begin(), comps.end(), [](const Component* a, const Component* b) { return a->ref < b->ref; });
    Writer w;
    w.objectStart();
    w.member("bomFormat", "CycloneDX");
    w.member("specVersion", "1.6");
    w.member("serialNumber", serial);
    w.member("version", 1);
    w.key("metadata");
    w.objectStart();
    w.key("tools");
    w.objectStart();
    w.key("components");
    w.arrayStart();
    w.item();
    w.objectStart();
    w.member("type", "application");
    w.member("name", "jolt");
    w.objectEnd();
    w.arrayEnd();
    w.objectEnd();
    w.key("component");
    cdxComponent(w, g.subject, std::nullopt);
    w.objectEnd();
    w.key("components");
    w.arrayStart();
    for (const auto* c : comps) {
        w.item();
        cdxComponent(w, *c, build.at(c->ref));
    }
    w.arrayEnd();
    std::map<std::string, std::set<std::string>> deps;
    deps[g.subject.ref];
    for (const auto* c : comps) deps[c->ref];
    for (const auto& e : g.edges) deps[e.from].insert(e.to);
    w.key("dependencies");
    w.arrayStart();
    for (const auto& [ref, on] : deps) {
        w.item();
        w.objectStart();
        w.member("ref", ref);
        w.key("dependsOn");
        w.arrayStart();
        for (const auto& t : on) w.element(t);
        w.arrayEnd();
        w.objectEnd();
    }
    w.arrayEnd();
    w.objectEnd();
    w.out += '\n';
    return w.out;
}

void spdxPackage(Writer& w, const Component& c) {
    w.objectStart();
    w.member("SPDXID", SpdxId(c.ref));
    w.member("name", c.name);
    if (!c.version.empty()) w.member("versionInfo", c.version);
    w.member("downloadLocation", c.download.empty() ? std::string("NOASSERTION") : c.download);
    w.memberBool("filesAnalyzed", false);
    if (!c.hashes.empty()) {
        w.key("checksums");
        w.arrayStart();
        for (const auto& h : c.hashes) {
            w.item();
            w.objectStart();
            w.member("algorithm", spdxAlg(h.alg));
            w.member("checksumValue", h.hex);
            w.objectEnd();
        }
        w.arrayEnd();
    }
    w.member("licenseConcluded", "NOASSERTION");
    const bool valid = c.license && !CheckExpression(*c.license);
    w.member("licenseDeclared", valid ? *c.license : std::string("NOASSERTION"));
    if (c.license && !valid) w.member("licenseComments", *c.license);
    w.member("copyrightText", "NOASSERTION");
    if (!c.purl.empty()) {
        w.key("externalRefs");
        w.arrayStart();
        w.item();
        w.objectStart();
        w.member("referenceCategory", "PACKAGE-MANAGER");
        w.member("referenceType", "purl");
        w.member("referenceLocator", c.purl);
        w.objectEnd();
        w.arrayEnd();
    }
    w.objectEnd();
}

std::string spdxText(const Graph& g, const std::string& name, const std::string& ns) {
    std::vector<const Component*> comps{&g.subject};
    for (const auto& c : g.components) comps.push_back(&c);
    std::sort(comps.begin(), comps.end(), [](const Component* a, const Component* b) { return SpdxId(a->ref) < SpdxId(b->ref); });
    struct Rel {
        std::string a, type, b;
        auto operator<=>(const Rel&) const = default;
    };
    std::set<Rel> rels;
    rels.insert(Rel{"SPDXRef-DOCUMENT", "DESCRIBES", SpdxId(g.subject.ref)});
    for (const auto& e : g.edges) {
        if (e.kind == Edge::Kind::runtime) rels.insert(Rel{SpdxId(e.from), edgeType(e.kind), SpdxId(e.to)});
        else rels.insert(Rel{SpdxId(e.to), edgeType(e.kind), SpdxId(e.from)});
    }
    std::vector<std::pair<std::string, const LicensedFile*>> files;
    for (const auto* c : comps) {
        for (const auto& f : c->files) {
            files.emplace_back(SpdxId(fileRef(*c, f)), &f);
            rels.insert(Rel{SpdxId(c->ref), "CONTAINS", SpdxId(fileRef(*c, f))});
        }
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    Writer w;
    w.objectStart();
    w.member("spdxVersion", "SPDX-2.3");
    w.member("dataLicense", "CC0-1.0");
    w.member("SPDXID", "SPDXRef-DOCUMENT");
    w.member("name", name);
    w.member("documentNamespace", ns);
    w.key("creationInfo");
    w.objectStart();
    w.member("created", "1970-01-01T00:00:00Z");
    w.key("creators");
    w.arrayStart();
    w.element("Tool: jolt");
    w.arrayEnd();
    w.objectEnd();
    w.key("packages");
    w.arrayStart();
    for (const auto* c : comps) {
        w.item();
        spdxPackage(w, *c);
    }
    w.arrayEnd();
    w.key("files");
    w.arrayStart();
    for (const auto& [id, f] : files) {
        w.item();
        w.objectStart();
        w.member("SPDXID", id);
        w.member("fileName", "./" + f->name);
        w.key("checksums");
        w.arrayStart();
        for (const auto& [alg, hex] : std::vector<std::pair<std::string, std::string>>{{"SHA1", f->sha1}, {"SHA256", f->sha256}}) {
            w.item();
            w.objectStart();
            w.member("algorithm", alg);
            w.member("checksumValue", hex);
            w.objectEnd();
        }
        w.arrayEnd();
        w.member("licenseConcluded", "NOASSERTION");
        w.member("copyrightText", "NOASSERTION");
        w.objectEnd();
    }
    w.arrayEnd();
    w.key("relationships");
    w.arrayStart();
    for (const auto& r : rels) {
        w.item();
        w.objectStart();
        w.member("spdxElementId", r.a);
        w.member("relationshipType", r.type);
        w.member("relatedSpdxElement", r.b);
        w.objectEnd();
    }
    w.arrayEnd();
    w.objectEnd();
    w.out += '\n';
    return w.out;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "sbom" || kind == "sbom.license"; }

const std::vector<cxx::FieldDecl>& Fields(const std::string& kind) { return kind == "sbom" ? sbomFields : licenseFields; }

std::optional<ExpressionError> CheckExpression(std::string_view text) {
    ExprParser p;
    p.end = text.size();
    for (std::size_t i = 0; i < text.size();) {
        char c = text[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++i;
            continue;
        }
        if (c == '(' || c == ')') {
            p.tokens.push_back(Token{std::string(1, c), i});
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < text.size() && text[j] != ' ' && text[j] != '\t' && text[j] != '\n' && text[j] != '\r' && text[j] != '(' && text[j] != ')') ++j;
        p.tokens.push_back(Token{std::string(text.substr(i, j - i)), i});
        i = j;
    }
    if (!p.orExpr()) return p.error;
    if (const Token* t = p.peek()) return ExpressionError{t->pos, std::format("\"{}\" where AND, OR or the end of the expression is expected", t->text)};
    return std::nullopt;
}

std::variant<LicenseJob, FieldError> CheckLicense(const cxx::FieldValues& f, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& fd) { return names ? names(fd) : fd; };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    LicenseJob j;
    if (auto it = f.find("files"); it != f.end()) {
        for (const auto& [name, v] : it->second.entries) {
            const bool absolute = name.starts_with("/") || name.starts_with("\\") || (name.size() > 1 && name[1] == ':');
            bool dotdot = false;
            for (std::size_t at = 0; at <= name.size();) {
                std::size_t next = name.find_first_of("/\\", at);
                if (next == std::string::npos) next = name.size();
                if (name.substr(at, next - at) == "..") dotdot = true;
                at = next + 1;
            }
            if (name.empty() || absolute || dotdot) {
                return FieldError{"files", in(std::format("{} has the name \"{}\", which {}: a name is a relative path without a .. part", n("files"), name,
                                                          name.empty() ? "is empty" : absolute ? "is absolute" : "has a .. part"))};
            }
            j.files.emplace_back(name, v);
        }
        std::sort(j.files.begin(), j.files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    if (auto it = f.find("sha256"); it != f.end()) {
        for (const auto& [name, v] : it->second.entries) {
            if (std::none_of(j.files.begin(), j.files.end(), [&](const auto& e) { return e.first == name; })) {
                return FieldError{"sha256", in(std::format("{} has the name \"{}\", which isn't a name of {}", n("sha256"), name, n("files")))};
            }
            const std::string pin = v.Plain();
            if (!pin.starts_with("sha256:") || !isHex64(std::string_view(pin).substr(7))) {
                return FieldError{"sha256", in(std::format("{} gives \"{}\" the value \"{}\", which isn't sha256: followed by 64 lower-case hexadecimal "
                                                           "characters",
                                                           n("sha256"), name, pin))};
            }
            j.sha256[name] = pin;
        }
    }
    if (auto it = f.find("license"); it != f.end() && !it->second.IsNone()) {
        const std::string text = it->second.Plain();
        if (auto e = CheckExpression(text)) {
            return FieldError{"license", in(std::format("{} \"{}\" isn't an SPDX license expression: at position {}, {}", n("license"), text, e->position,
                                                        e->message))};
        }
        j.license = text;
    }
    if (j.files.empty() && !j.license) {
        return FieldError{"files", in(std::format("{} is empty and {} is none: rule.sbom.license declares a license, license files or both", n("files"),
                                                  n("license")))};
    }
    return j;
}

std::vector<std::string> LicenseOutputs() { return {LicenseManifest, "sha256/"}; }

std::string EncodeLicenseManifest(const LicenseManifestData& m) {
    Writer w;
    w.objectStart();
    if (m.expression) w.member("expression", *m.expression);
    w.key("files");
    w.arrayStart();
    for (const auto& f : m.files) {
        w.item();
        w.objectStart();
        w.member("name", f.name);
        w.member("sha256", f.sha256);
        w.member("sha1", f.sha1);
        w.objectEnd();
    }
    w.arrayEnd();
    w.objectEnd();
    w.out += '\n';
    return w.out;
}

std::variant<LicenseManifestData, std::string> DecodeLicenseManifest(std::string_view text) {
    json::Value v;
    if (json::Unmarshal(text, &v) || !v.IsObject()) return std::string("it isn't a JSON object");
    LicenseManifestData m;
    if (v["expression"].IsString()) m.expression = v["expression"].AsString().str();
    if (v["files"].IsArray()) {
        for (const auto& f : v["files"].AsArray()) {
            if (!f["name"].IsString() || !f["sha256"].IsString() || !f["sha1"].IsString()) return std::string("a file has no name or hash");
            m.files.push_back(LicensedFile{f["name"].AsString().str(), f["sha256"].AsString().str(), f["sha1"].AsString().str()});
        }
    }
    return m;
}

std::variant<std::string, FieldError> CheckFormat(const cxx::FieldValues& f, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names) {
    auto it = f.find("format");
    const std::string format = it == f.end() ? std::string("cyclonedx") : it->second.Plain();
    if (format != "cyclonedx" && format != "spdx") {
        return FieldError{"format", std::format("the task \"{}\": {} \"{}\" is neither \"cyclonedx\" nor \"spdx\"", task, names ? names("format") : "format",
                                                format)};
    }
    return format;
}

std::string DocumentName(const std::string& task, const std::string& format) { return task + (format == "spdx" ? ".spdx.json" : ".cdx.json"); }

std::vector<std::string> Outputs(const std::string& task, const std::string& format) { return {DocumentName(task, format), "licenses/"}; }

std::map<std::string, bool> BuildTime(const Graph& g) {
    std::map<std::string, std::vector<std::string>> runtime;
    for (const auto& e : g.edges) {
        if (e.kind == Edge::Kind::runtime) runtime[e.from].push_back(e.to);
    }
    std::set<std::string> reached{g.subject.ref};
    std::vector<std::string> stack{g.subject.ref};
    while (!stack.empty()) {
        std::string x = std::move(stack.back());
        stack.pop_back();
        for (const auto& t : runtime[x]) {
            if (reached.insert(t).second) stack.push_back(t);
        }
    }
    std::map<std::string, bool> out;
    for (const auto& c : g.components) out[c.ref] = !reached.contains(c.ref);
    return out;
}

std::string CycloneDX(const Graph& g) {
    const std::string unnumbered = cdxText(g, "");
    return cdxText(g, Uuid5(unnumbered));
}

std::string SPDX(const Graph& g, const std::string& name) {
    const std::string unnumbered = spdxText(g, name, "");
    return spdxText(g, name, Uuid5(unnumbered));
}

std::string PercentEncode(std::string_view s, std::string_view safe) {
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~' ||
            safe.find(static_cast<char>(c)) != std::string_view::npos) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += digits[c >> 4];
            out += digits[c & 15];
        }
    }
    return out;
}

std::string Purl(const std::string& type, const std::string& ns, const std::string& name, const std::string& version,
                 std::vector<std::pair<std::string, std::string>> qualifiers) {
    std::string out = "pkg:" + type + "/";
    for (std::size_t at = 0; !ns.empty() && at <= ns.size();) {
        std::size_t next = ns.find('/', at);
        if (next == std::string::npos) next = ns.size();
        if (next > at) out += PercentEncode(std::string_view(ns).substr(at, next - at)) + "/";
        at = next + 1;
    }
    out += PercentEncode(name);
    if (!version.empty()) out += "@" + PercentEncode(version);
    std::erase_if(qualifiers, [](const auto& q) { return q.second.empty(); });
    std::sort(qualifiers.begin(), qualifiers.end());
    for (std::size_t k = 0; k < qualifiers.size(); ++k) {
        out += (k == 0 ? "?" : "&") + qualifiers[k].first + "=" + PercentEncode(qualifiers[k].second, ":/@+");
    }
    return out;
}

std::string SpdxId(const std::string& ref) {
    std::string out = "SPDXRef-";
    for (char c : ref) out += idChar(c) ? c : '-';
    return out + "-" + Sha256Hex(ref).substr(0, 8);
}

std::string Uuid5(std::string_view name) {
    // Jolt's namespace, 6e2ba1ea-9028-577f-95ce-cc320245f2cb.
    static constexpr unsigned char ns[16] = {0x6e, 0x2b, 0xa1, 0xea, 0x90, 0x28, 0x57, 0x7f, 0x95, 0xce, 0xcc, 0x32, 0x02, 0x45, 0xf2, 0xcb};
    std::string data(reinterpret_cast<const char*>(ns), sizeof ns);
    data += name;
    auto sum = gopp::sha1::Sum(data);
    std::array<gopp::byte, 16> b;
    std::copy_n(sum.begin(), 16, b.begin());
    b[6] = static_cast<gopp::byte>((static_cast<unsigned>(b[6]) & 0x0f) | 0x50);
    b[8] = static_cast<gopp::byte>((static_cast<unsigned>(b[8]) & 0x3f) | 0x80);
    const std::string h = hexOf(b);
    return std::format("urn:uuid:{}-{}-{}-{}-{}", h.substr(0, 8), h.substr(8, 4), h.substr(12, 4), h.substr(16, 4), h.substr(20));
}

std::string Sha256Hex(std::string_view data) { return hexOf(gopp::sha256::Sum256(data)); }
std::string Sha1Hex(std::string_view data) { return hexOf(gopp::sha1::Sum(data)); }
std::string Sha512Hex(std::string_view data) { return hexOf(gopp::sha512::Sum512(data)); }

bool IsLicenseFileName(std::string_view name) {
    std::string upper;
    for (char c : name) upper += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    return upper.starts_with("LICENSE") || upper.starts_with("LICENCE") || upper.starts_with("COPYING") || upper.starts_with("NOTICE");
}

std::string CrateLicense(std::string_view license) {
    std::string out;
    for (char c : license) {
        if (c == '/') out += " OR ";
        else out += c;
    }
    // "MIT / Apache-2.0" leaves doubled spaces.
    std::string clean;
    for (char c : out) {
        if (c == ' ' && !clean.empty() && clean.back() == ' ') continue;
        clean += c;
    }
    return clean;
}

WheelMetadata ParseWheelMetadata(std::string_view text) {
    WheelMetadata m;
    std::optional<std::string> license, expression;
    std::string* last = nullptr;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t nl = text.find('\n', at);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(at, nl - at);
        at = nl + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty()) break;  // the body follows
        if ((line[0] == ' ' || line[0] == '\t') && last) {
            *last += "\n" + std::string(line.substr(line.find_first_not_of(" \t")));
            continue;
        }
        last = nullptr;
        auto colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        std::string key(line.substr(0, colon));
        std::string value(line.substr(colon + 1));
        value.erase(0, value.find_first_not_of(" \t"));
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
        std::string lower;
        for (char c : key) lower += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (lower == "name") m.name = value;
        else if (lower == "version") m.version = value;
        else if (lower == "license-expression") expression = value;
        else if (lower == "license") {
            license = value;
            last = &*license;
        } else if (lower == "license-file") m.license_files.push_back(value);
    }
    if (expression) m.license = expression;
    else if (license && !license->empty() && !CheckExpression(*license)) m.license = license;
    return m;
}

}  // namespace jolt::sbom
