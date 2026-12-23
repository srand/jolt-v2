#include "oci/build.hpp"
#include "files/paths.hpp"

#include "cache/links.hpp"
#include "dsl/eval.hpp"
#include "oci/layout.hpp"
#include "oci/run.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <deque>
#include <format>
#include <functional>
#include <sstream>
#include <system_error>

namespace jolt::oci {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
namespace json = gopp::json;
using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

const std::vector<FieldDecl> buildFields = {
    field("source", str()),
    field("context", ValueType::Of(ValueType::Kind::path), {}, true),
    field("buildargs", ValueType::MapOf(str())),
    field("labels", ValueType::MapOf(str())),
    field("annotations", ValueType::MapOf(str())),
    field("target", str()),
    field("platform", str()),
    field("tags", ValueType::ListOf(str())),
    field("compression", ValueType::EnumOf({"off", "gz", "bz2", "xz", "zst", "lz4"})),
    field("extract", ValueType::Of(ValueType::Kind::boolean)),
    field("squash", ValueType::Of(ValueType::Kind::boolean)),
    field("platforms", ValueType::ListOf(str())),
};

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    std::size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// An image reference as Dockerfiles and tags write it: [<registry>/]<repository>[:<tag>].
bool isImageName(const std::string& s) {
    if (s.empty() || s.find('@') != std::string::npos) return false;
    if (ParseReference(s)) return true;
    return ParseReference("localhost/" + s).has_value();
}

// ---- words: quotes and variables, as a Dockerfile's lexer reads them

using Vars = std::map<std::string, std::string>;

// Expands $NAME, ${NAME}, ${NAME:-word} and ${NAME:+word} in s, outside
// single quotes; \$ is a dollar.
std::string expand(const std::string& s, const Vars& vars, bool inSingle = false) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if (c == '\\' && k + 1 < s.size() && s[k + 1] == '$') {
            out += '$';
            ++k;
            continue;
        }
        if (c != '$' || inSingle || k + 1 >= s.size()) {
            out += c;
            continue;
        }
        auto value = [&](const std::string& name) {
            auto it = vars.find(name);
            return it == vars.end() ? std::string() : it->second;
        };
        if (s[k + 1] == '{') {
            std::size_t close = s.find('}', k + 2);
            if (close == std::string::npos) {
                out += c;
                continue;
            }
            std::string inner = s.substr(k + 2, close - k - 2);
            std::size_t op = inner.find(':');
            if (op != std::string::npos && op + 1 < inner.size() && (inner[op + 1] == '-' || inner[op + 1] == '+')) {
                std::string name = inner.substr(0, op), word = expand(inner.substr(op + 2), vars);
                bool set = vars.contains(name) && !value(name).empty();
                out += inner[op + 1] == '-' ? (set ? value(name) : word) : (set ? word : std::string());
            } else {
                out += value(inner);
            }
            k = close;
            continue;
        }
        std::size_t e = k + 1;
        while (e < s.size() && (std::isalnum(static_cast<unsigned char>(s[e])) || s[e] == '_')) ++e;
        if (e == k + 1) {
            out += c;
            continue;
        }
        out += value(s.substr(k + 1, e - k - 1));
        k = e - 1;
    }
    return out;
}

// The words of s, split at unquoted white space, with quotes removed and
// variables expanded.
std::vector<std::string> words(const std::string& s, const Vars& vars) {
    std::vector<std::string> out;
    std::string cur;
    bool have = false;
    for (std::size_t k = 0; k < s.size();) {
        char c = s[k];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (have) out.push_back(cur);
            cur.clear();
            have = false;
            ++k;
            continue;
        }
        have = true;
        if (c == '\'') {
            std::size_t close = s.find('\'', k + 1);
            if (close == std::string::npos) close = s.size();
            cur += s.substr(k + 1, close - k - 1);
            k = close + 1;
            continue;
        }
        if (c == '"') {
            std::string inner;
            std::size_t j = k + 1;
            for (; j < s.size() && s[j] != '"'; ++j) {
                if (s[j] == '\\' && j + 1 < s.size() && (s[j + 1] == '"' || s[j + 1] == '\\')) ++j;
                inner += s[j];
            }
            cur += expand(inner, vars);
            k = j + 1;
            continue;
        }
        // An unquoted run up to white space or a quote.
        std::size_t j = k;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\n' && s[j] != '\r' && s[j] != '"' && s[j] != '\'') {
            if (s[j] == '\\' && j + 1 < s.size()) ++j;
            ++j;
        }
        std::string run = s.substr(k, j - k);
        std::string unescaped;
        for (std::size_t i = 0; i < run.size(); ++i) {
            if (run[i] == '\\' && i + 1 < run.size() && run[i + 1] != '$') ++i;
            unescaped += run[i];
        }
        cur += expand(unescaped, vars);
        k = j;
    }
    if (have) out.push_back(cur);
    return out;
}

// A JSON array of strings, if s is one.
std::optional<std::vector<std::string>> jsonArray(const std::string& s) {
    std::string t = trim(s);
    if (!t.starts_with("[")) return std::nullopt;
    json::Value v;
    if (json::Unmarshal(std::string_view(t), &v) || !v.IsArray()) return std::nullopt;
    std::vector<std::string> out;
    for (std::size_t k = 0; k < v.size(); ++k) {
        if (!v[k].IsString()) return std::nullopt;
        out.push_back(v[k].AsString().str());
    }
    return out;
}

// key=value words, as ENV and LABEL write them; ENV's legacy "KEY value".
std::optional<std::vector<std::pair<std::string, std::string>>> keyValues(const std::string& args, const Vars& vars, bool legacy) {
    std::vector<std::pair<std::string, std::string>> out;
    auto ws = words(args, vars);
    if (ws.empty()) return std::nullopt;
    if (legacy && ws[0].find('=') == std::string::npos) {
        std::string t = trim(args);
        std::size_t sp = t.find_first_of(" \t");
        if (sp == std::string::npos) return std::nullopt;
        std::string rest = trim(t.substr(sp));
        auto vs = words(rest, vars);
        std::string value;
        for (const auto& v : vs) value += (value.empty() ? "" : " ") + v;
        out.emplace_back(ws[0], value);
        return out;
    }
    for (const auto& w : ws) {
        auto eq = w.find('=');
        if (eq == std::string::npos || eq == 0) return std::nullopt;
        out.emplace_back(w.substr(0, eq), w.substr(eq + 1));
    }
    return out;
}

// The here-document markers of an instruction's args, in order: <<NAME,
// <<-NAME, <<"NAME" and <<'NAME', each starting a word.
struct Marker {
    std::string name;
    bool strip = false;  // <<-
    bool quoted = false;
};

std::vector<Marker> heredocMarkers(const std::string& args) {
    std::vector<Marker> out;
    for (std::size_t k = args.find("<<"); k != std::string::npos; k = args.find("<<", k + 2)) {
        if (k > 0 && args[k - 1] != ' ' && args[k - 1] != '\t') continue;
        std::size_t j = k + 2;
        Marker m;
        if (j < args.size() && args[j] == '-') {
            m.strip = true;
            ++j;
        }
        char q = j < args.size() && (args[j] == '"' || args[j] == '\'') ? args[j] : 0;
        if (q) ++j;
        std::size_t e = j;
        while (e < args.size() && (std::isalnum(static_cast<unsigned char>(args[e])) || args[e] == '_')) ++e;
        if (e == j || std::isdigit(static_cast<unsigned char>(args[j]))) continue;
        m.name = args.substr(j, e - j);
        if (q) {
            if (e >= args.size() || args[e] != q) continue;
            m.quoted = true;
        }
        out.push_back(m);
    }
    return out;
}

// ---- COPY and ADD

struct Copy {
    std::string from;   // a stage, or "" for the context
    std::string chown;  // as written: <user>[:<group>], names or numbers
    std::optional<std::pair<int, int>> owner;  // chown, resolved when the stage runs
    std::optional<int> chmod;
    bool link = false, parents = false, keepGitDir = false;
    std::vector<std::string> exclude;  // --exclude patterns (DOCKER-005)
    std::string checksum;              // ADD --checksum: the SHA-256, hexadecimal
    std::vector<std::string> sources;
    std::string dest;
    std::map<std::string, Heredoc> heredocs;  // the sources that are here-documents, by their words
};

std::optional<int> number(const std::string& s) {
    if (s.empty() || s.size() > 9 || !std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) return std::nullopt;
    return std::stoi(s);
}

bool isHex(const std::string& s, std::size_t n) {
    return s.size() == n && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// An ADD source that is a git repository: a URL whose path ends in .git, or
// with a git@ or git:// scheme (DOCKER-005).
bool isGitSource(const std::string& s) {
    if (s.starts_with("git@") || s.starts_with("git://")) return true;
    if (s.find("://") == std::string::npos) return false;
    std::string base = s.substr(0, s.find('#'));
    return base.ends_with(".git");
}

bool isUrlSource(const std::string& s) { return s.find("://") != std::string::npos || s.starts_with("git@"); }

// A git source's URL, commit and directory below the checkout, as
// <url>#<commit>[:<dir>].
struct GitSource {
    std::string url, commit, dir;
};

GitSource gitSource(const std::string& s) {
    GitSource g;
    auto hash = s.find('#');
    g.url = s.substr(0, hash);
    if (hash == std::string::npos) return g;
    std::string ref = s.substr(hash + 1);
    auto colon = ref.find(':');
    g.commit = ref.substr(0, colon);
    if (colon != std::string::npos) g.dir = ref.substr(colon + 1);
    return g;
}

std::variant<Copy, std::string> parseCopy(const std::string& keyword, const std::string& args, const Vars& vars,
                                          const std::vector<Heredoc>& heredocs = {}) {
    Copy c;
    std::string rest = trim(args);
    while (rest.starts_with("--")) {
        std::size_t sp = rest.find_first_of(" \t");
        std::string flag = rest.substr(0, sp);
        rest = sp == std::string::npos ? std::string() : trim(rest.substr(sp));
        std::size_t eq = flag.find('=');
        std::string name = flag.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
        std::string value = eq == std::string::npos ? std::string() : expand(flag.substr(eq + 1), vars);
        auto boolean = [&](bool& to) -> std::optional<std::string> {
            if (eq == std::string::npos || value == "true") to = true;
            else if (value == "false") to = false;
            else return std::format("{} --{}={} isn't true or false", keyword, name, value);
            return std::nullopt;
        };
        if (name == "from" && keyword == "COPY") {
            c.from = lower(value);
        } else if (name == "chown") {
            auto colon = value.find(':');
            if (value.empty() || value.substr(0, colon).empty() || (colon != std::string::npos && value.substr(colon + 1).empty())) {
                return std::format("{} --chown={} isn't <user>[:<group>]", keyword, value);
            }
            c.chown = value;
        } else if (name == "chmod") {
            bool octal = !value.empty() && value.size() <= 4 && std::all_of(value.begin(), value.end(), [](char x) { return x >= '0' && x <= '7'; });
            if (!octal) return std::format("{} --chmod={} isn't an octal mode, as --chmod=755", keyword, value);
            c.chmod = std::stoi(value, nullptr, 8);
        } else if (name == "link") {
            if (auto e = boolean(c.link)) return *e;
        } else if (name == "parents") {
            if (auto e = boolean(c.parents)) return *e;
        } else if (name == "exclude") {
            if (value.empty()) return std::format("{} --exclude needs a pattern", keyword);
            c.exclude.push_back(value);
        } else if (name == "checksum" && keyword == "ADD") {
            if (!value.starts_with("sha256:") || !isHex(value.substr(7), 64)) {
                return std::format("ADD --checksum={} isn't sha256: and 64 lower-case hexadecimal characters", value);
            }
            c.checksum = value.substr(7);
        } else if (name == "keep-git-dir" && keyword == "ADD") {
            if (auto e = boolean(c.keepGitDir)) return *e;
        } else {
            return std::format("{} {} isn't supported", keyword, flag.substr(0, eq));
        }
    }
    std::vector<std::string> ws;
    if (auto a = jsonArray(rest)) {
        for (auto& w : *a) ws.push_back(expand(w, vars));
    } else {
        ws = words(rest, vars);
    }
    if (ws.size() < 2) return std::format("{} needs a source and a destination", keyword);
    c.dest = ws.back();
    ws.pop_back();
    c.sources = ws;
    bool url = false;
    for (const auto& s : c.sources) {
        if (s.starts_with("<<")) {
            auto m = heredocMarkers(s);
            auto h = m.empty() ? heredocs.end() : std::find_if(heredocs.begin(), heredocs.end(), [&](const Heredoc& d) { return d.name == m[0].name; });
            if (h == heredocs.end()) return std::format("{} {}: there is no such here-document", keyword, s);
            c.heredocs[s] = *h;
            continue;
        }
        if (!isUrlSource(s)) continue;
        if (keyword == "COPY") {
            return std::format("COPY {}: COPY copies from the context or a stage; ADD fetches a URL pinned with --checksum, or a git repository pinned to a "
                               "commit",
                               s);
        }
        url = true;
        if (isGitSource(s)) {
            if (!s.starts_with("https://")) return std::format("ADD {}: Jolt fetches a git repository over https:// only, as rule.git does", s);
            GitSource g = gitSource(s);
            if (!isHex(g.commit, 40)) {
                return std::format("ADD {}: the ref must be a full commit id, 40 lower-case hexadecimal characters, as {}#<commit>, so that what Jolt "
                                   "fetches is pinned",
                                   s, g.url);
            }
            if (!c.checksum.empty()) return std::format("ADD {}: --checksum applies to an http or https URL, not to a git repository", s);
            continue;
        }
        if (!s.starts_with("https://") && !s.starts_with("http://")) return std::format("ADD {}: Jolt fetches http, https and git URLs only", s);
        if (c.checksum.empty()) {
            return std::format("ADD {}: --checksum is required for a URL, as --checksum=sha256:<64 lower-case hexadecimal characters>, so that what "
                               "Jolt fetches is pinned",
                               s);
        }
    }
    if (!c.checksum.empty() && !url) return std::string("ADD --checksum applies to an http or https URL source");
    return c;
}

std::vector<std::string> components(const std::string& p) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t next = p.find('/', k);
        if (next == std::string::npos) next = p.size();
        std::string part = p.substr(k, next - k);
        if (part == "..") {
            if (!out.empty()) out.pop_back();
        } else if (!part.empty() && part != ".") {
            out.push_back(part);
        }
        k = next + 1;
    }
    return out;
}

std::string join(const std::vector<std::string>& parts, std::size_t n) {
    std::string out;
    for (std::size_t k = 0; k < n && k < parts.size(); ++k) out += (out.empty() ? "" : "/") + parts[k];
    return out;
}

bool glob(const char* p, const char* s) {
    for (; *p; ++p, ++s) {
        if (*p == '*') {
            for (const char* t = s;; ++t) {
                if (glob(p + 1, t)) return true;
                if (!*t) return false;
            }
        }
        if (!*s || (*p != '?' && *p != *s)) return false;
    }
    return !*s;
}

// A file a source matched, and the path it matched as: the file itself,
// or a directory above it whose contents are copied.
struct Match {
    std::string file;
    std::string root;
};

std::vector<Match> match(const std::string& pattern, const std::vector<std::string>& listing) {
    std::vector<std::string> pc = components(pattern);
    std::vector<Match> out;
    for (const auto& f : listing) {
        std::vector<std::string> fc = components(f);
        if (fc.size() < pc.size()) continue;
        bool ok = true;
        for (std::size_t k = 0; k < pc.size() && ok; ++k) ok = glob(pc[k].c_str(), fc[k].c_str());
        if (ok) out.push_back(Match{f, join(fc, pc.size())});
    }
    return out;
}

bool hasWildcard(const std::string& s) { return s.find_first_of("*?") != std::string::npos; }

// Whether the pattern's parts from p match the path's parts from s, a **
// part matching any number of parts (DOCKER-005).
bool globParts(const std::vector<std::string>& pat, std::size_t p, const std::vector<std::string>& path, std::size_t s) {
    if (p == pat.size()) return s == path.size();
    if (pat[p] == "**") {
        for (std::size_t k = s; k <= path.size(); ++k) {
            if (globParts(pat, p + 1, path, k)) return true;
        }
        return false;
    }
    return s < path.size() && glob(pat[p].c_str(), path[s].c_str()) && globParts(pat, p + 1, path, s + 1);
}

// The patterns of a .dockerignore file's text: one per line, # comments
// and blank lines skipped; an exception starts with !.
struct IgnorePattern {
    std::vector<std::string> parts;
    bool exception = false;
};

std::vector<IgnorePattern> ignorePatterns(const std::string& text) {
    std::vector<IgnorePattern> out;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        std::string t = trim(l);
        if (t.empty() || t.starts_with("#")) continue;
        IgnorePattern p;
        if (t.starts_with("!")) {
            p.exception = true;
            t = trim(t.substr(1));
        }
        p.parts = components(t);
        if (p.parts.empty()) continue;
        out.push_back(std::move(p));
    }
    return out;
}

// Whether a pattern matches the path or a directory above it.
bool ignoreMatches(const std::vector<std::string>& pattern, const std::string& path) {
    auto parts = components(path);
    for (std::size_t n = 1; n <= parts.size(); ++n) {
        if (globParts(pattern, 0, std::vector<std::string>(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(n)), 0)) return true;
    }
    return false;
}

// ---- the walk through a Dockerfile's stages

const std::set<std::string> configKeywords = {"ENV", "ARG", "LABEL", "WORKDIR", "USER", "ENTRYPOINT", "CMD", "EXPOSE", "VOLUME", "STOPSIGNAL"};

std::variant<std::vector<Instruction>, DockerfileError> parse(const std::string& text) {
    std::vector<Instruction> out;
    std::vector<std::string> lines;
    {
        std::istringstream in(text);
        for (std::string l; std::getline(in, l);) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(l);
        }
    }
    // The parser directives, at the very top (DOCKER-005): escape, and
    // syntax, which is accepted and ignored, as are others.
    char escape = '\\';
    std::size_t first = 0;
    for (; first < lines.size(); ++first) {
        std::string t = trim(lines[first]);
        if (!t.starts_with("#")) break;
        std::string d = trim(t.substr(1));
        auto eq = d.find('=');
        if (eq == std::string::npos) break;
        std::string name = lower(trim(d.substr(0, eq))), value = trim(d.substr(eq + 1));
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; })) break;
        if (name == "escape") {
            if (value != "\\" && value != "`") {
                return DockerfileError{static_cast<int>(first) + 1, std::format("the escape directive's value {} isn't \\ or `", value)};
            }
            escape = value[0];
        }
    }
    // With escape=`, a backquote escapes as a backslash does by default,
    // and a backslash is an ordinary character.
    auto translate = [&](const std::string& s) {
        if (escape == '\\') return s;
        std::string r;
        for (std::size_t k = 0; k < s.size(); ++k) {
            if (s[k] == '\\') {
                r += "\\\\";
            } else if (s[k] == '`' && k + 1 < s.size()) {
                r += '\\';
                r += s[++k];
            } else {
                r += s[k];
            }
        }
        return r;
    };
    Instruction cur;
    bool open = false;
    // Ends the instruction that starts at cur.line and whose last line is
    // k, reading the here-documents that follow it (DOCKER-005).
    auto finish = [&](std::size_t& k) -> std::optional<DockerfileError> {
        cur.args = translate(cur.args);
        if (cur.keyword == "RUN" || cur.keyword == "COPY" || cur.keyword == "ADD") {
            for (const auto& m : heredocMarkers(cur.args)) {
                Heredoc h;
                h.name = m.name;
                h.expand = !m.quoted;
                bool ended = false;
                for (++k; k < lines.size(); ++k) {
                    std::string l = lines[k];
                    if (m.strip) l.erase(0, std::min(l.size(), l.find_first_not_of('\t')));
                    if (l == m.name) {
                        ended = true;
                        break;
                    }
                    h.body += l + "\n";
                }
                if (!ended) return DockerfileError{cur.line, std::format("{}: no line {} ends the here-document <<{}", cur.keyword, m.name, m.name)};
                cur.heredocs.push_back(std::move(h));
            }
        }
        out.push_back(cur);
        return std::nullopt;
    };
    for (std::size_t k = first; k < lines.size(); ++k) {
        std::string t = trim(lines[k]);
        if (t.starts_with("#") || t.empty()) continue;
        bool more = t.back() == escape;
        if (more) t = trim(t.substr(0, t.size() - 1));
        if (!open) {
            cur = Instruction{};
            cur.line = static_cast<int>(k) + 1;
            std::size_t sp = t.find_first_of(" \t");
            cur.keyword = upper(t.substr(0, sp));
            cur.args = sp == std::string::npos ? std::string() : trim(t.substr(sp));
        } else {
            cur.args += " " + t;
        }
        open = more;
        if (!open) {
            if (auto e = finish(k)) return *e;
        }
    }
    if (open) {
        std::size_t k = lines.size();
        if (auto e = finish(k)) return *e;
    }
    return out;
}

// The stage a --from or FROM names: by name, or by its index.
std::optional<std::size_t> stageNamed(const std::vector<Stage>& stages, std::size_t before, const std::string& name) {
    for (std::size_t k = 0; k < before; ++k) {
        if (!stages[k].name.empty() && stages[k].name == lower(name)) return k;
    }
    if (auto i = number(name); i && static_cast<std::size_t>(*i) < before) return static_cast<std::size_t>(*i);
    return std::nullopt;
}

// The global ARGs' values.
// Docker's automatic platform arguments (DOCKER-006): TARGET* of the
// platform being built, BUILD* of the configuration's.
void platformArgs(Vars& vars, const std::string& prefix, const std::string& platform) {
    std::string os = platform.substr(0, platform.find('/'));
    std::string rest = platform.find('/') == std::string::npos ? std::string() : platform.substr(platform.find('/') + 1);
    vars[prefix + "PLATFORM"] = platform;
    vars[prefix + "OS"] = os;
    vars[prefix + "ARCH"] = rest.substr(0, rest.find('/'));
    vars[prefix + "VARIANT"] = rest.find('/') == std::string::npos ? std::string() : rest.substr(rest.find('/') + 1);
}

Vars globalArgs(const std::vector<Instruction>& args, const BuildJob& job) {
    Vars vars;
    platformArgs(vars, "TARGET", job.platform);
    platformArgs(vars, "BUILD", job.build_platform.empty() ? job.platform : job.build_platform);
    for (const auto& a : args) {
        std::string t = trim(a.args);
        auto eq = t.find('=');
        std::string name = trim(t.substr(0, eq));
        if (auto it = job.buildargs.find(name); it != job.buildargs.end()) {
            vars[name] = it->second;
        } else if (eq != std::string::npos) {
            auto ws = words(t.substr(eq + 1), vars);
            vars[name] = ws.empty() ? std::string() : ws[0];
        } else {
            vars[name];
        }
    }
    return vars;
}

// An ARG inside a stage: the build argument, its default, or the global's.
void stageArg(const std::string& args, const BuildJob& job, const Vars& globals, Vars& vars) {
    std::string t = trim(args);
    auto eq = t.find('=');
    std::string name = trim(t.substr(0, eq));
    if (auto it = job.buildargs.find(name); it != job.buildargs.end()) {
        vars[name] = it->second;
    } else if (eq != std::string::npos) {
        auto ws = words(t.substr(eq + 1), vars);
        vars[name] = ws.empty() ? std::string() : ws[0];
    } else if (auto g = globals.find(name); g != globals.end()) {
        vars[name] = g->second;
    } else {
        vars[name];
    }
}

// A duration as HEALTHCHECK's flags write it, Go's: 30s, 1m30s, 500ms, 1.5h;
// in nanoseconds.
std::optional<double> duration(const std::string& s) {
    static const std::vector<std::pair<std::string, double>> units = {{"ns", 1}, {"us", 1e3}, {"µs", 1e3}, {"ms", 1e6}, {"s", 1e9}, {"m", 60e9}, {"h", 3600e9}};
    if (s == "0") return 0.0;
    double total = 0;
    std::size_t k = 0;
    if (s.empty()) return std::nullopt;
    while (k < s.size()) {
        std::size_t start = k;
        while (k < s.size() && (std::isdigit(static_cast<unsigned char>(s[k])) || s[k] == '.')) ++k;
        if (k == start) return std::nullopt;
        double n = 0;
        try {
            n = std::stod(s.substr(start, k - start));
        } catch (...) {
            return std::nullopt;
        }
        std::size_t best = 0;
        double scale = 0;
        for (const auto& [u, f] : units) {
            if (s.compare(k, u.size(), u) == 0 && u.size() > best) {
                best = u.size();
                scale = f;
            }
        }
        if (best == 0) return std::nullopt;
        k += best;
        total += n * scale;
    }
    return std::floor(total);
}

// HEALTHCHECK's args as the image configuration's Healthcheck (DOCKER-005):
// NONE, or CMD and a command, after --interval, --timeout,
// --start-period, --start-interval and --retries.
std::variant<json::Value, std::string> healthcheck(const std::string& args) {
    json::Value h(json::Value::object{});
    std::string rest = trim(args);
    while (rest.starts_with("--")) {
        std::size_t sp = rest.find_first_of(" \t");
        std::string flag = rest.substr(0, sp);
        rest = sp == std::string::npos ? std::string() : trim(rest.substr(sp));
        std::size_t eq = flag.find('=');
        std::string name = flag.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
        std::string value = eq == std::string::npos ? std::string() : flag.substr(eq + 1);
        static const std::map<std::string, const char*> durations = {
            {"interval", "Interval"}, {"timeout", "Timeout"}, {"start-period", "StartPeriod"}, {"start-interval", "StartInterval"}};
        if (auto d = durations.find(name); d != durations.end()) {
            auto ns = duration(value);
            if (!ns) return std::format("HEALTHCHECK --{}={} isn't a duration, as 30s or 1m30s", name, value);
            if (*ns != 0 && *ns < 1e6) return std::format("HEALTHCHECK --{}={} is shorter than 1ms", name, value);
            if (*ns != 0) h[d->second] = json::Value(*ns);
        } else if (name == "retries") {
            auto n = number(value);
            if (!n) return std::format("HEALTHCHECK --retries={} isn't a number", value);
            if (*n != 0) h["Retries"] = json::Value(*n);
        } else {
            return std::format("HEALTHCHECK {} isn't supported", flag.substr(0, eq));
        }
    }
    std::size_t sp = rest.find_first_of(" \t");
    std::string kind = upper(rest.substr(0, sp));
    std::string cmd = sp == std::string::npos ? std::string() : trim(rest.substr(sp));
    json::Value::array test;
    if (kind == "NONE") {
        if (!cmd.empty() || h.AsObject().size() > 0) return std::string("HEALTHCHECK NONE takes no flags and no command");
        test.push_back(json::Value("NONE"));
    } else if (kind == "CMD") {
        if (cmd.empty()) return std::string("HEALTHCHECK CMD needs a command");
        if (auto a = jsonArray(cmd)) {
            if (a->empty()) return std::string("HEALTHCHECK CMD [] has no command");
            test.push_back(json::Value("CMD"));
            for (const auto& x : *a) test.push_back(json::Value(gopp::string(x)));
        } else {
            test.push_back(json::Value("CMD-SHELL"));
            test.push_back(json::Value(gopp::string(cmd)));
        }
    } else {
        return std::string("HEALTHCHECK takes NONE, or CMD and a command");
    }
    h["Test"] = json::Value(std::move(test));
    return h;
}

// The instructions an ONBUILD may record (DOCKER-005): any but FROM,
// MAINTAINER and ONBUILD.
const std::set<std::string> triggerKeywords = {"RUN",  "COPY",       "ADD", "ENV",        "ARG",   "LABEL",      "WORKDIR", "USER",
                                               "CMD", "ENTRYPOINT", "EXPOSE", "VOLUME", "STOPSIGNAL", "SHELL", "HEALTHCHECK"};

// An instruction an ONBUILD's args name.
Instruction triggerInstruction(const std::string& text, int line) {
    Instruction i;
    i.line = line;
    i.trigger = true;
    std::string t = trim(text);
    std::size_t sp = t.find_first_of(" \t");
    i.keyword = upper(t.substr(0, sp));
    i.args = sp == std::string::npos ? std::string() : trim(t.substr(sp));
    return i;
}

// The files a COPY or ADD with --exclude leaves out (DOCKER-005): a pattern
// matches the file's path below the source it matched as, or its path in
// the context or stage.
bool excludedBy(const std::vector<std::string>& exclude, const std::string& file, const std::string& root) {
    for (const auto& x : exclude) {
        auto pat = components(x);
        if (pat.empty()) continue;
        std::string below = root == file ? filepath::Base(file).str() : (root.empty() ? file : file.substr(root.size() + 1));
        if (ignoreMatches(pat, below) || ignoreMatches(pat, file)) return true;
    }
    return false;
}

}  // namespace

std::vector<std::string> InstructionText(const Instruction& ins) {
    std::vector<std::string> out{ins.keyword, ins.args};
    for (const auto& h : ins.heredocs) {
        out.push_back(h.name);
        out.push_back(h.body);
        out.push_back(h.expand ? "expand" : "literal");
    }
    if (ins.trigger) out.push_back("onbuild");
    return out;
}

bool IgnorePatternMatches(const std::string& pattern, const std::string& path) {
    auto pat = components(pattern);
    return !pat.empty() && ignoreMatches(pat, path);
}

std::vector<std::string> Unignored(const std::vector<std::string>& listing, const std::string& text) {
    auto patterns = ignorePatterns(text);
    if (patterns.empty()) return listing;
    std::vector<std::string> out;
    for (const auto& f : listing) {
        bool excluded = false;
        for (const auto& p : patterns) {
            if (ignoreMatches(p.parts, f)) excluded = !p.exception;
        }
        if (!excluded) out.push_back(f);
    }
    return out;
}

std::optional<std::string> IgnoreFile(const BuildJob& job, const std::function<bool(const std::string&)>& isFile) {
    if (!job.text && isFile(job.source + ".dockerignore")) return job.source + ".dockerignore";
    // A context in a job's output has its .dockerignore there, read when
    // the job runs (DOCKER-001 rule 1).
    if (!job.context_output.producer.empty()) return std::nullopt;
    std::string root = job.context.empty() ? std::string(".dockerignore") : job.context + "/.dockerignore";
    if (isFile(root)) return root;
    return std::nullopt;
}

namespace {

}  // namespace

const std::vector<FieldDecl>& BuildFields() { return buildFields; }

namespace {

// A RUN --mount's value: comma-separated options, key=value or a bare
// boolean (DOCKER-004 rule 7).
std::variant<RunMount, std::string> parseMount(const std::string& value) {
    RunMount m;
    m.type = "bind";
    std::vector<std::pair<std::string, std::optional<std::string>>> opts;
    for (std::size_t k = 0; k <= value.size();) {
        std::size_t comma = value.find(',', k);
        if (comma == std::string::npos) comma = value.size();
        std::string part = trim(value.substr(k, comma - k));
        k = comma + 1;
        if (part.empty()) continue;
        auto eq = part.find('=');
        std::string key = lower(trim(part.substr(0, eq)));
        std::optional<std::string> v;
        if (eq != std::string::npos) {
            std::string x = trim(part.substr(eq + 1));
            if (x.size() >= 2 && (x.front() == '"' || x.front() == '\'') && x.back() == x.front()) x = x.substr(1, x.size() - 2);
            v = x;
        }
        if (key == "type") {
            m.type = v.value_or("");
            continue;
        }
        opts.emplace_back(key, v);
    }
    if (m.type == "ssh") {
        return std::string("RUN --mount=type=ssh isn't supported: Jolt gives a RUN step no SSH agent; fetch what it needs with rule.git and copy it or "
                           "mount it from the context");
    }
    static const std::map<std::string, std::set<std::string>> allowed = {
        {"bind", {"target", "dst", "destination", "from", "source", "src", "rw", "readwrite"}},
        {"tmpfs", {"target", "dst", "destination", "size"}},
        {"secret", {"target", "dst", "destination", "id", "env", "required"}},
        {"cache", {"target", "dst", "destination", "id", "sharing", "mode", "uid", "gid"}},
    };
    auto known = allowed.find(m.type);
    if (known == allowed.end()) {
        return std::format("RUN --mount type={} isn't supported: a RUN step mounts bind, tmpfs, secret or cache", m.type);
    }
    auto boolean = [](const std::optional<std::string>& v) -> std::optional<bool> {
        if (!v || *v == "true" || *v == "1") return true;
        if (*v == "false" || *v == "0") return false;
        return std::nullopt;
    };
    for (const auto& [key, v] : opts) {
        if (!known->second.contains(key)) return std::format("RUN --mount=type={} option {} isn't supported", m.type, key);
        auto need = [&]() -> std::optional<std::string> {
            if (!v || v->empty()) return std::format("RUN --mount=type={} option {} needs a value", m.type, key);
            return std::nullopt;
        };
        if (key == "target" || key == "dst" || key == "destination") {
            if (auto e = need()) return *e;
            m.target = *v;
        } else if (key == "from") {
            if (auto e = need()) return *e;
            m.from = *v;
        } else if (key == "source" || key == "src") {
            if (auto e = need()) return *e;
            m.source = *v;
        } else if (key == "rw" || key == "readwrite" || key == "required") {
            auto b = boolean(v);
            if (!b) return std::format("RUN --mount=type={} option {}={} isn't true or false", m.type, key, *v);
            (key == "required" ? m.required : m.rw) = *b;
        } else if (key == "size") {
            if (auto e = need()) return *e;
            m.size = *v;
        } else if (key == "id") {
            if (auto e = need()) return *e;
            m.id = *v;
        } else if (key == "env") {
            if (auto e = need()) return *e;
            m.env = *v;
        } else if (key == "sharing") {
            if (!v || (*v != "shared" && *v != "private" && *v != "locked")) {
                return std::format("RUN --mount=type=cache option sharing={} isn't shared, private or locked", v.value_or(""));
            }
            m.sharing = *v;
        } else if (key == "mode") {
            bool octal = v && !v->empty() && v->size() <= 4 && std::all_of(v->begin(), v->end(), [](char x) { return x >= '0' && x <= '7'; });
            if (!octal) return std::format("RUN --mount=type=cache option mode={} isn't an octal mode", v.value_or(""));
            m.mode = std::stoi(*v, nullptr, 8);
        } else if (key == "uid" || key == "gid") {
            auto n = v ? number(*v) : std::nullopt;
            if (!n || *n > 65535) return std::format("RUN --mount=type=cache option {}={} isn't a number from 0 to 65535", key, v.value_or(""));
            (key == "uid" ? m.uid : m.gid) = *n;
        }
    }
    if (m.type == "secret") {
        if (m.id.empty()) return std::string("RUN --mount=type=secret needs id, the name of the secret");
        if (m.target.empty() && m.env.empty()) m.target = "/run/secrets/" + m.id;
    } else if (m.target.empty()) {
        return std::format("RUN --mount=type={} needs target", m.type);
    }
    if (m.type == "bind" && m.source.empty()) m.source = ".";
    if (m.type == "cache" && m.id.empty()) m.id = m.target;
    return m;
}

}  // namespace

std::variant<RunStep, std::string> ParseRun(const std::string& args, const std::map<std::string, std::string>& vars,
                                            const std::vector<Heredoc>& heredocs) {
    RunStep r;
    std::string rest = trim(args);
    while (rest.starts_with("--")) {
        std::size_t sp = rest.find_first_of(" \t");
        std::string flag = rest.substr(0, sp);
        rest = sp == std::string::npos ? std::string() : trim(rest.substr(sp));
        std::size_t eq = flag.find('=');
        std::string name = flag.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
        std::string value = eq == std::string::npos ? std::string() : expand(flag.substr(eq + 1), vars);
        if (name == "network") {
            if (value == "host") {
                return std::string("RUN --network=host isn't supported: a RUN step has the machine's network only when the task grants caps.network to "
                                   "rule.oci.build (use rule.oci.build { use caps.network })");
            }
            if (value != "none" && value != "default") return std::format("RUN --network={} isn't supported: it is none or default", value);
            r.network = value;
        } else if (name == "mount") {
            auto m = parseMount(value);
            if (auto* e = std::get_if<std::string>(&m)) return *e;
            r.mounts.push_back(std::get<RunMount>(std::move(m)));
        } else {
            return std::format("RUN {} isn't supported", flag.substr(0, eq));
        }
    }
    if (auto a = jsonArray(rest)) {
        r.exec = true;
        r.argv = *a;
        if (r.argv.empty()) return std::string("RUN [] has no command");
    } else {
        r.script = rest;
        if (r.script.empty()) return std::string("RUN needs a command");
        // Here-documents (DOCKER-005): a command that is only <<NAME is the
        // document; else the shell reads the documents after the command.
        if (!heredocs.empty()) {
            auto ws = words(rest, {});
            if (ws.size() == 1 && heredocs.size() == 1 && heredocMarkers(rest).size() == 1) {
                r.script = heredocs[0].body;
            } else {
                for (const auto& h : heredocs) r.script += "\n" + h.body + h.name;
            }
        }
    }
    return r;
}

std::variant<BuildJob, FieldError> CheckBuild(const cxx::FieldValues& f, const std::string& task, const std::string& taskDir, const std::string& platform,
                                              bool tagsGiven, const WorkspaceFiles& files,
                                              const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& fieldName) { return names ? names(fieldName) : fieldName; };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    auto get = [&](const char* name) -> const Value* {
        auto it = f.find(name);
        return it == f.end() ? nullptr : &it->second;
    };
    auto map = [&](const char* name) {
        std::map<std::string, std::string> out;
        if (const Value* v = get(name)) {
            for (const auto& [k, x] : v->entries) out[k] = x.Plain();
        }
        return out;
    };
    BuildJob j;
    std::string source = get("source") ? get("source")->Plain() : std::string("Dockerfile");
    if (source.empty()) source = "Dockerfile";
    if (source.find('\n') != std::string::npos) {
        j.text = true;
        j.source = source;
    } else {
        auto p = dsl::ResolvePath(taskDir, source);
        if (!p) return FieldError{"source", in(std::format("{} \"{}\" leaves the workspace", n("source"), source))};
        j.source = *p;
        if (files.is_file && !files.is_file(j.source)) return FieldError{"source", in(std::format("{} \"{}\" doesn't exist", n("source"), j.source))};
    }
    // The rule's default "." is the task's directory (DSL-002).
    j.context = taskDir;
    if (const Value* c = get("context")) {
        if (c->producer.empty()) {
            j.context = c->text;
        } else {
            j.context_output = *c;  // DOCKER-001 rule 1
            j.context.clear();
        }
    }
    if (j.context == ".") j.context.clear();
    while (j.context.ends_with("/")) j.context.pop_back();
    if (j.context_output.producer.empty() && files.is_dir && !files.is_dir(j.context.empty() ? std::string(".") : j.context)) {
        return FieldError{"context", in(std::format("{} \"{}\" isn't a directory of the workspace", n("context"), j.context.empty() ? "." : j.context))};
    }
    j.buildargs = map("buildargs");
    j.labels = map("labels");
    j.annotations = map("annotations");
    j.target = get("target") ? get("target")->Plain() : std::string();
    j.platform = get("platform") ? get("platform")->Plain() : std::string();
    if (j.platform.empty()) j.platform = platform;
    if (!IsPlatform(j.platform)) return FieldError{"platform", in(std::format("{} \"{}\" isn't of the form <os>/<arch>[/<variant>]", n("platform"), j.platform))};
    if (const Value* t = get("tags")) {
        for (const auto& x : t->items) j.tags.push_back(x.Plain());
    }
    if (j.tags.empty() && tagsGiven) return FieldError{"tags", in(std::format("{} is empty; an image needs a tag", n("tags")))};
    if (j.tags.empty()) j.tags.push_back(task);
    for (const auto& t : j.tags) {
        if (!isImageName(t)) return FieldError{"tags", in(std::format("{} has \"{}\", which isn't a valid image reference", n("tags"), t))};
    }
    j.compression = get("compression") ? get("compression")->Plain() : std::string("off");
    if (const Value* e = get("extract")) j.extract = e->b;
    if (const Value* fr = get("froms")) {
        for (const auto& [k, v] : fr->entries) j.froms[k] = v;
    }
    if (const Value* st = get("stage")) j.stage = static_cast<std::size_t>(st->i);
    if (const Value* si = get("stage_inputs")) {
        for (const auto& [k, v] : si->entries) j.stage_inputs[static_cast<std::size_t>(std::stoul(k))] = v;
    }
    if (const Value* r = get("run")) j.run = static_cast<std::size_t>(r->i);
    if (const Value* rl = get("run_layers")) {
        for (const auto& [k, v] : rl->entries) j.run_layers[static_cast<std::size_t>(std::stoul(k))] = v;
    }
    if (const Value* sq = get("squash")) j.squash = sq->b;
    j.build_platform = get("build_platform") ? get("build_platform")->Plain() : std::string();
    if (j.build_platform.empty()) j.build_platform = platform;
    if (const Value* ps = get("platforms")) {
        for (const auto& p : ps->items) {
            std::string x = p.Plain();
            if (!IsPlatform(x)) return FieldError{"platforms", in(std::format("{} has \"{}\", which isn't of the form <os>/<arch>[/<variant>]", n("platforms"), x))};
            if (std::find(j.platforms.begin(), j.platforms.end(), x) != j.platforms.end()) {
                return FieldError{"platforms", in(std::format("{} has \"{}\" twice", n("platforms"), x))};
            }
            j.platforms.push_back(x);
        }
    }
    if (const Value* ix = get("index")) j.index = ix->entries;
    if (const Value* m = get("index_member")) j.index_member = m->b;
    if (const Value* ob = get("onbuild")) {
        for (const auto& [k, v] : ob->entries) {
            auto& triggers = j.onbuild[k];
            for (const auto& t : v.items) triggers.push_back(t.Plain());
        }
    }
    return j;
}

std::variant<Plan, DockerfileError> PlanBuild(const std::string& text, const BuildJob& job, const std::set<std::string>& images) {
    auto parsed = parse(text);
    if (auto* e = std::get_if<DockerfileError>(&parsed)) return *e;
    Plan plan;
    for (const auto& ins : std::get<std::vector<Instruction>>(parsed)) {
        if (ins.keyword == "FROM") {
            Stage s;
            s.line = ins.line;
            std::string a = trim(ins.args);
            // FROM --platform=<platform> (DOCKER-006).
            while (a.starts_with("--")) {
                std::size_t sp = a.find_first_of(" \t");
                std::string flag = a.substr(0, sp);
                if (!flag.starts_with("--platform=")) return DockerfileError{ins.line, std::format("FROM {} isn't supported", flag.substr(0, flag.find('=')))};
                s.platform = flag.substr(11);
                a = sp == std::string::npos ? std::string() : trim(a.substr(sp));
            }
            std::vector<std::string> ws;
            std::istringstream ss(a);
            for (std::string w; ss >> w;) ws.push_back(w);
            if (ws.size() == 3 && lower(ws[1]) == "as") {
                s.name = lower(ws[2]);
            } else if (ws.size() != 1) {
                return DockerfileError{ins.line, "FROM takes an image, and optionally AS and a stage name"};
            }
            s.from = ws[0];
            plan.stages.push_back(s);
            continue;
        }
        if (plan.stages.empty()) {
            if (ins.keyword != "ARG") return DockerfileError{ins.line, std::format("{} comes before the first FROM; only ARG may", ins.keyword)};
            plan.global_args.push_back(ins);
            continue;
        }
        plan.stages.back().instructions.push_back(ins);
    }
    if (plan.stages.empty()) return DockerfileError{0, "the Dockerfile has no FROM"};
    const Vars globals = globalArgs(plan.global_args, job);
    // Each stage's platform: FROM --platform's, else the job's (DOCKER-006).
    for (auto& st : plan.stages) {
        if (st.platform.empty()) {
            st.platform = job.platform;
            continue;
        }
        std::string p = expand(st.platform, globals);
        if (!IsPlatform(p)) return DockerfileError{st.line, std::format("FROM --platform={} isn't of the form <os>/<arch>[/<variant>]", p)};
        st.platform = p;
    }

    // The ONBUILD triggers of each stage's base run right after its FROM,
    // as if written there (DOCKER-005): those the dependency that builds an
    // image declares, or an earlier stage's own.
    for (std::size_t k = 0; k < plan.stages.size(); ++k) {
        std::string from = expand(plan.stages[k].from, globals);
        std::vector<std::string> triggers;
        if (auto st = stageNamed(plan.stages, k, from)) {
            for (const auto& ins : plan.stages[*st].instructions) {
                if (ins.keyword == "ONBUILD" && !ins.trigger) triggers.push_back(ins.args);
            }
        } else if (auto it = job.onbuild.find(from); it != job.onbuild.end()) {
            triggers = it->second;
        }
        std::vector<Instruction> inserted;
        for (const auto& t : triggers) inserted.push_back(triggerInstruction(t, plan.stages[k].line));
        auto& ins = plan.stages[k].instructions;
        ins.insert(ins.begin(), inserted.begin(), inserted.end());
    }

    // The target and the stages it needs.
    std::size_t target = plan.stages.size() - 1;
    if (!job.target.empty()) {
        auto t = stageNamed(plan.stages, plan.stages.size(), job.target);
        if (!t) return DockerfileError{0, std::format("the Dockerfile has no stage named \"{}\"", job.target)};
        target = *t;
    }
    std::set<std::size_t> needed;
    std::vector<std::size_t> todo{target};
    while (!todo.empty()) {
        std::size_t k = todo.back();
        todo.pop_back();
        if (!needed.insert(k).second) continue;
        const Stage& s = plan.stages[k];
        if (auto from = stageNamed(plan.stages, k, expand(s.from, globals))) todo.push_back(*from);
        for (const auto& ins : s.instructions) {
            // A RUN step's bind mount from an earlier stage (DOCKER-004).
            if (ins.keyword == "RUN") {
                auto r = ParseRun(ins.args, globals, ins.heredocs);
                if (auto* rs = std::get_if<RunStep>(&r)) {
                    for (const auto& m : rs->mounts) {
                        if (m.from.empty()) continue;
                        if (auto st = stageNamed(plan.stages, k, m.from)) todo.push_back(*st);
                    }
                }
                continue;
            }
            if (ins.keyword != "COPY") continue;
            auto c = parseCopy(ins.keyword, ins.args, globals, ins.heredocs);
            if (auto* cp = std::get_if<Copy>(&c); cp && !cp->from.empty()) {
                auto st = stageNamed(plan.stages, k, cp->from);
                if (!st) return DockerfileError{ins.line, std::format("COPY --from={} names no earlier stage", cp->from)};
                todo.push_back(*st);
            }
        }
    }
    plan.built.assign(needed.begin(), needed.end());
    plan.target = target;

    // Each built stage: its FROM, and its instructions with the variables
    // they see.
    for (std::size_t k : plan.built) {
        const Stage& s = plan.stages[k];
        std::string from = expand(s.from, globals);
        auto& deps = plan.stage_deps[k];
        if (auto st = stageNamed(plan.stages, k, from)) deps.push_back(*st);
        if (lower(from) != "scratch" && !stageNamed(plan.stages, k, from)) {
            if (!images.contains(from)) {
                return DockerfileError{s.line, std::format("FROM {}: no dependency provides the image \"{}\", and the task doesn't pull it with "
                                                           "rule.oci.pull on an earlier use line; require a task that pulls or builds it, or "
                                                           "pull it in the task",
                                                           from, from)};
            }
            if (std::find(plan.images.begin(), plan.images.end(), from) == plan.images.end()) plan.images.push_back(from);
            plan.stage_images[k].push_back(from);
        }
        Vars vars;
        // What a RUN step reads so far: the stage's FROM, and the stages of
        // the COPY --from before it (DOCKER-004 rule 8).
        std::vector<std::size_t> stepStages = deps;
        std::vector<std::string> stepImages = plan.stage_images[k];
        for (std::size_t idx = 0; idx < s.instructions.size(); ++idx) {
            const Instruction& ins = s.instructions[idx];
            if (ins.keyword == "RUN") {
                auto r = ParseRun(ins.args, vars, ins.heredocs);
                if (auto* e = std::get_if<std::string>(&r)) return DockerfileError{ins.line, *e};
                Plan::Run run;
                run.stage = k;
                run.index = idx;
                run.line = ins.line;
                run.stages = stepStages;
                run.images = stepImages;
                for (const auto& m : std::get<RunStep>(r).mounts) {
                    if (m.type == "secret") run.secrets.push_back(m.id);
                    if (m.type != "bind") continue;
                    if (m.from.empty()) {
                        plan.sources.push_back(Plan::Source{ins.line, m.source, k, idx, true, {}});
                    } else if (auto st = stageNamed(plan.stages, k, m.from)) {
                        if (std::find(run.stages.begin(), run.stages.end(), *st) == run.stages.end()) run.stages.push_back(*st);
                        if (std::find(deps.begin(), deps.end(), *st) == deps.end()) deps.push_back(*st);
                    } else if (images.contains(m.from)) {
                        if (std::find(run.images.begin(), run.images.end(), m.from) == run.images.end()) run.images.push_back(m.from);
                        if (std::find(plan.images.begin(), plan.images.end(), m.from) == plan.images.end()) plan.images.push_back(m.from);
                        auto& si = plan.stage_images[k];
                        if (std::find(si.begin(), si.end(), m.from) == si.end()) si.push_back(m.from);
                    } else {
                        return DockerfileError{ins.line, std::format("RUN --mount from={} names no earlier stage and no image a dependency provides",
                                                                     m.from)};
                    }
                }
                plan.runs.push_back(std::move(run));
                continue;
            }
            if (ins.keyword == "ARG") {
                stageArg(ins.args, job, globals, vars);
                continue;
            }
            if (ins.keyword == "ENV") {
                auto kv = keyValues(ins.args, vars, true);
                if (!kv) return DockerfileError{ins.line, "ENV takes KEY=VALUE pairs"};
                for (const auto& [key, v] : *kv) vars[key] = v;
                continue;
            }
            if (ins.keyword == "LABEL" && !keyValues(ins.args, vars, false)) return DockerfileError{ins.line, "LABEL takes KEY=VALUE pairs"};
            if (ins.keyword == "COPY" || ins.keyword == "ADD") {
                auto c = parseCopy(ins.keyword, ins.args, vars, ins.heredocs);
                if (auto* e = std::get_if<std::string>(&c)) return DockerfileError{ins.line, *e};
                const Copy& cp = std::get<Copy>(c);
                if (cp.from.empty()) {
                    // Here-documents and URLs aren't the context's files.
                    for (const auto& src : cp.sources) {
                        if (cp.heredocs.contains(src) || isUrlSource(src)) continue;
                        plan.sources.push_back(Plan::Source{ins.line, src, k, idx, false, cp.exclude});
                    }
                } else if (auto st = stageNamed(plan.stages, k, cp.from)) {
                    if (std::find(deps.begin(), deps.end(), *st) == deps.end()) deps.push_back(*st);
                    if (std::find(stepStages.begin(), stepStages.end(), *st) == stepStages.end()) stepStages.push_back(*st);
                }
                continue;
            }
            if (ins.keyword == "ONBUILD") {
                std::string t = trim(ins.args);
                std::string kw = upper(t.substr(0, t.find_first_of(" \t")));
                if (kw.empty()) return DockerfileError{ins.line, "ONBUILD needs an instruction"};
                if (kw == "FROM" || kw == "MAINTAINER" || kw == "ONBUILD") {
                    return DockerfileError{ins.line, std::format("ONBUILD {} isn't allowed: a trigger is any instruction but FROM, MAINTAINER and ONBUILD", kw)};
                }
                if (!triggerKeywords.contains(kw)) return DockerfileError{ins.line, std::format("ONBUILD {} isn't supported", kw)};
                continue;
            }
            if (ins.keyword == "SHELL") {
                auto a = jsonArray(ins.args);
                if (!a || a->empty()) return DockerfileError{ins.line, "SHELL takes a JSON array of strings, as SHELL [\"/bin/bash\", \"-c\"]"};
                continue;
            }
            if (ins.keyword == "HEALTHCHECK") {
                auto h = healthcheck(ins.args);
                if (auto* e = std::get_if<std::string>(&h)) return DockerfileError{ins.line, *e};
                continue;
            }
            if (ins.keyword == "MAINTAINER") {
                if (trim(ins.args).empty()) return DockerfileError{ins.line, "MAINTAINER needs a name"};
                continue;
            }
            if (!configKeywords.contains(ins.keyword)) {
                return DockerfileError{ins.line, std::format("{} isn't supported: Jolt supports FROM, RUN, COPY, ADD, ENV, ARG, LABEL, WORKDIR, USER, "
                                                             "ENTRYPOINT, CMD, EXPOSE, VOLUME, STOPSIGNAL, SHELL, HEALTHCHECK, ONBUILD and MAINTAINER",
                                                             ins.keyword)};
            }
        }
    }
    return plan;
}

std::string StageLabel(const Plan& plan, std::size_t stage) {
    const std::string& name = plan.stages.at(stage).name;
    return name.empty() ? std::to_string(stage) : name;
}

const Plan::Run* RunAt(const Plan& plan, std::size_t stage, std::size_t index) {
    for (const auto& r : plan.runs) {
        if (r.stage == stage && r.index == index) return &r;
    }
    return nullptr;
}

std::vector<std::string> OnBuildTriggers(const Plan& plan) {
    std::vector<std::string> out;
    for (const auto& ins : plan.stages.at(plan.target).instructions) {
        if (ins.keyword == "ONBUILD" && !ins.trigger) out.push_back(trim(ins.args));
    }
    return out;
}

std::string RunOutput(const Plan& plan, const Plan::Run& run) { return std::format("run-{}-line{}.layer.tar", StageLabel(plan, run.stage), run.line); }

std::variant<std::vector<std::string>, DockerfileError> ContextFiles(const Plan& plan, const std::vector<std::string>& listing,
                                                                     std::optional<std::size_t> stage, std::optional<std::size_t> step) {
    std::set<std::string> out;
    for (const auto& s : plan.sources) {
        if (stage && s.stage != *stage) continue;
        if (step ? (s.mount ? s.index != *step : s.index >= *step) : s.mount) continue;
        auto ms = match(s.pattern, listing);
        if (ms.empty()) return DockerfileError{s.line, std::format("the source \"{}\" matches no file of the context", s.pattern)};
        // What --exclude leaves out isn't read (DOCKER-005).
        std::erase_if(ms, [&](const Match& m) { return excludedBy(s.exclude, m.file, m.root); });
        for (const auto& m : ms) out.insert(m.file);
    }
    return std::vector<std::string>(out.begin(), out.end());
}

std::vector<std::string> BuildOutputs(const std::string& task, const BuildJob& job, const Plan& plan) {
    if (job.stage && *job.stage != plan.target) return {"stage-" + StageLabel(plan, *job.stage) + ".oci.stage"};
    if (job.index_member) return {"image-" + PlatformLabel(job.platform) + ".oci.image"};
    if (job.extract) return {"rootfs/", task + ".digest"};
    return {task + (job.compression == "off" || job.compression.empty() ? ".oci.tar" : ".oci.tar." + job.compression), task + ".digest"};
}

std::variant<cxx::Command, std::string> TranslateBuild(const cxx::FieldValues& fields, const cxx::Context& ctx) {
    auto checked = CheckBuild(fields, ctx.task_name, ctx.task_dir, ctx.target_os + "/" + ctx.target_arch, false, {});
    if (auto* e = std::get_if<FieldError>(&checked)) return e->message;
    const BuildJob& j = std::get<BuildJob>(checked);
    cxx::Command c;
    // The job that assembles the index reads each platform's image
    // (DOCKER-006).
    if (!j.index.empty()) {
        for (const auto& [p, v] : j.index) c.inputs.push_back(v);
        c.outputs = {ctx.task_name + (j.compression == "off" || j.compression.empty() ? ".oci.tar" : ".oci.tar." + j.compression), ctx.task_name + ".digest"};
        return c;
    }
    std::string text = j.source;
    if (!j.text) {
        auto t = ctx.read_file ? ctx.read_file(j.source) : std::nullopt;
        if (!t) return std::format("the task \"{}\": the Dockerfile {} can't be read", ctx.task_name, j.source);
        text = *t;
        c.inputs.push_back(Value::Path(j.source));
    }
    std::set<std::string> images;
    for (const auto& [k, v] : j.froms) images.insert(k);
    auto plan = PlanBuild(text, j, images);
    if (auto* e = std::get_if<DockerfileError>(&plan)) return e->line > 0 ? std::format("{}:{}: {}", j.text ? "the Dockerfile" : j.source, e->line, e->message) : e->message;
    std::vector<std::string> listing;
    const bool produced = !j.context_output.producer.empty();
    // A context in a job's output is an input as a whole, which the job
    // waits for; the files its COPY and ADD read are found when it runs
    // (DOCKER-001 rule 5).
    if (produced) c.inputs.push_back(j.context_output);
    // The files and symbolic links of the context, links never followed.
    const auto& below = ctx.entries_below ? ctx.entries_below : ctx.files_below;
    if (below && !produced) {
        std::string prefix = j.context.empty() ? std::string() : j.context + "/";
        for (const auto& f : below(j.context.empty() ? std::string(".") : j.context)) {
            if (f.starts_with(prefix)) listing.push_back(f.substr(prefix.size()));
        }
    }
    const Plan& pl = std::get<Plan>(plan);
    // .dockerignore excludes files of the context, and is an input itself
    // (DOCKER-005).
    auto ignore = IgnoreFile(j, [&](const std::string& p) { return ctx.read_file && ctx.read_file(p).has_value(); });
    if (ignore) listing = Unignored(listing, ctx.read_file(*ignore).value_or(""));
    auto files = produced ? std::variant<std::vector<std::string>, DockerfileError>(std::vector<std::string>{}) : ContextFiles(pl, listing, j.stage, j.run);
    if (auto* e = std::get_if<DockerfileError>(&files)) return std::format("{}:{}: {}", j.text ? "the Dockerfile" : j.source, e->line, e->message);
    for (const auto& f : std::get<std::vector<std::string>>(files)) c.inputs.push_back(Value::Path(j.context.empty() ? f : j.context + "/" + f));
    if (ignore && std::find(c.inputs.begin(), c.inputs.end(), Value::Path(*ignore)) == c.inputs.end()) c.inputs.push_back(Value::Path(*ignore));
    // An oci.run job (DOCKER-004): the images and stages its step reads,
    // and the layers of the stage's earlier RUN steps.
    if (j.stage && j.run) {
        const Plan::Run* r = RunAt(pl, *j.stage, *j.run);
        if (!r) return std::format("the stage {} has no RUN at instruction {}", StageLabel(pl, *j.stage), *j.run);
        for (const auto& name : r->images) c.inputs.push_back(j.froms.at(name));
        for (std::size_t d : r->stages) {
            auto si = j.stage_inputs.find(d);
            if (si == j.stage_inputs.end()) return std::format("the stage {} reads the stage {}, whose job isn't declared", StageLabel(pl, *j.stage), StageLabel(pl, d));
            c.inputs.push_back(si->second);
        }
        for (const auto& [idx, v] : j.run_layers) {
            if (idx < *j.run) c.inputs.push_back(v);
        }
        c.outputs = {RunOutput(pl, *r)};
        return c;
    }
    for (const auto& [idx, v] : j.run_layers) c.inputs.push_back(v);
    if (j.stage) {
        if (auto it = pl.stage_images.find(*j.stage); it != pl.stage_images.end()) {
            for (const auto& name : it->second) c.inputs.push_back(j.froms.at(name));
        }
        if (auto it = pl.stage_deps.find(*j.stage); it != pl.stage_deps.end()) {
            for (std::size_t d : it->second) {
                auto si = j.stage_inputs.find(d);
                if (si == j.stage_inputs.end()) return std::format("the stage {} reads the stage {}, whose job isn't declared", StageLabel(pl, *j.stage), StageLabel(pl, d));
                c.inputs.push_back(si->second);
            }
        }
    } else {
        for (const auto& name : pl.images) c.inputs.push_back(j.froms.at(name));
    }
    c.outputs = BuildOutputs(ctx.task_name, j, pl);
    return c;
}

// ---- assembling the image

namespace {

constexpr const char* epoch = "1970-01-01T00:00:00Z";

// An entry of a layer.
struct Entry {
    char type = 'f';  // f file, d directory, l symbolic link
    int mode = 0644;
    int uid = 0, gid = 0;
    std::string file;  // a file's content
    std::string link;  // a link's target
};

// A layer of the image: its blob and diff id.
struct Layer {
    std::string digest, diffId, mediaType;
    std::int64_t size = 0;
    std::string file;
};

struct State {
    json::Value config = json::Value(json::Value::object{});  // the configuration's "config"
    std::vector<Layer> layers;
    json::Value::array history;
    Vars vars;  // ARG and ENV values its instructions see
    Vars args;  // the stage's ARG values, which RUN steps see too (DOCKER-004)
    std::string rootfs;  // once materialized, for COPY --from
    std::string author;  // MAINTAINER (DOCKER-005)
    // The layers and history entries of its base, below those the stage
    // adds, which squash merges (DOCKER-005).
    std::size_t base_layers = 0, base_history = 0;
    // Its paths as the first tree_layers layers leave them, without
    // content, for COPY and ADD destinations (DOCKER-001).
    std::map<std::string, Entry> tree;
    std::size_t tree_layers = 0;
};

// An error's text as std::error_code's message gives it for a system
// call's errno ("No such file or directory"), or as the error gives it.
std::string errorText(const gopp::error& err) {
    if (const auto* n = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(n->Code);
    return err.Error().str();
}

// The size of a regular file, or why there is none, as
// std::filesystem::file_size.
std::pair<std::int64_t, gopp::error> fileSize(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    if (!err && fi->IsDir()) err = gopp::syscall::EISDIR_;
    else if (!err && !fi->Mode().IsRegular()) err = gopp::syscall::ENOTSUP_;
    if (err) return {-1, err};
    return {fi->Size(), nullptr};
}

// Reads what can be read of the file p into each, until each returns an
// error, which is returned.
gopp::error eachChunk(const std::string& p, const std::function<gopp::error(std::span<const gopp::byte>)>& each) {
    auto [in, oerr] = gos::Open(p);
    if (oerr) return nullptr;
    std::array<gopp::byte, 65536> buf;
    gopp::error out;
    for (;;) {
        auto [n, rerr] = in->Read(std::span<gopp::byte>(buf.data(), buf.size()));
        if (n > 0) {
            if ((out = each(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))))) break;
        }
        if (rerr) break;
    }
    in->Close();
    return out;
}

// The mode bits of a tar header or stat as a FileMode: permissions,
// setuid, setgid and sticky.
gos::FileMode modeOf(std::int64_t m) {
    gos::FileMode mode = static_cast<gopp::uint32>(m & 0777);
    if (m & 04000) mode |= gos::ModeSetuid;
    if (m & 02000) mode |= gos::ModeSetgid;
    if (m & 01000) mode |= gos::ModeSticky;
    return mode;
}

// A copy of the regular file from at to, which doesn't exist, with from's
// mode, as std::filesystem::copy_file makes it.
gopp::error copyFile(const std::string& from, const std::string& to) {
    auto [in, oerr] = gos::Open(from);
    if (oerr) return oerr;
    auto [fi, serr] = in->Stat();
    if (serr) {
        in->Close();
        return serr;
    }
    gos::FileMode mode = fi->Mode() & (gos::ModePerm | gos::ModeSetuid | gos::ModeSetgid | gos::ModeSticky);
    auto [out, cerr] = gos::OpenFile(to, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_EXCL_, mode);
    if (cerr) {
        in->Close();
        return cerr;
    }
    auto [n, err] = gopp::io::Copy(*out, *in);
    (void)n;
    in->Close();
    if (!err) err = out->Chmod(mode);
    if (auto clerr = out->Close(); !err) err = clerr;
    return err;
}

std::string sha256File(const std::string& p) {
    auto h = gopp::sha256::New();
    (void)eachChunk(p, [&](std::span<const gopp::byte> got) -> gopp::error {
        (void)h->Write(got);
        return nullptr;
    });
    auto sum = h->Sum(gopp::slice<gopp::byte>());
    static const char digits[] = "0123456789abcdef";
    std::string out = "sha256:";
    for (auto c : std::span<const gopp::byte>(sum)) {
        out += digits[static_cast<unsigned char>(c) >> 4];
        out += digits[static_cast<unsigned char>(c) & 15];
    }
    return out;
}

// Writes the entries, sorted by path, as an uncompressed tar with every
// time 0, and returns its layer.
std::variant<Layer, std::string> writeLayer(const std::map<std::string, Entry>& entries, const std::string& file) {
    namespace tar = gopp::tar;
    auto [f, err] = gopp::os::Create(file);
    if (err) return std::format("{}: {}", file, err.Error().str());
    auto tw = tar::NewWriter(f);
    for (const auto& [path, e] : entries) {
        tar::Header h;
        h.Name = gopp::string(e.type == 'd' ? path + "/" : path);
        h.Mode = e.mode;
        h.Uid = e.uid;
        h.Gid = e.gid;
        h.ModTime = gopp::time::Unix(0, 0);
        h.Format = tar::FormatPAX;
        if (e.type == 'd') {
            h.Typeflag = tar::TypeDir;
        } else if (e.type == 'l') {
            h.Typeflag = tar::TypeSymlink;
            h.Linkname = gopp::string(e.link);
        } else {
            h.Typeflag = tar::TypeReg;
            auto [size, serr] = fileSize(e.file);
            if (serr) return std::format("{}: {}", e.file, errorText(serr));
            h.Size = size;
        }
        if (auto we = tw->WriteHeader(h)) return std::format("can't write {} in a layer: {}", path, we.Error().str());
        if (e.type != 'f') continue;
        if (auto we = eachChunk(e.file, [&](std::span<const gopp::byte> got) { return tw->Write(got).second; })) {
            return std::format("can't write {} in a layer: {}", path, we.Error().str());
        }
    }
    if (auto ce = tw->Close()) return std::format("can't write {}: {}", file, ce.Error().str());
    if (auto ce = f->Close()) return std::format("can't write {}: {}", file, ce.Error().str());
    Layer l;
    l.file = file;
    l.digest = l.diffId = sha256File(file);
    l.mediaType = OciLayer;
    l.size = fileSize(file).first;
    return l;
}

// Whether a file starts with gzip's magic.
bool gzipped(const std::string& p) {
    auto [in, err] = gos::Open(p);
    if (err) return false;
    std::array<gopp::byte, 2> m{};
    auto [n, rerr] = gopp::io::ReadFull(*in, std::span<gopp::byte>(m));
    in->Close();
    return n == 2 && static_cast<unsigned char>(m[0]) == 0x1f && static_cast<unsigned char>(m[1]) == 0x8b;
}

// Reads the tar archive in file (gzip-compressed or not), calling each for
// every entry with a reader of its content; false if it isn't a tar.
using EntryFn = std::function<std::optional<std::string>(const gopp::tar::Header&, gopp::io::Reader&)>;
std::variant<bool, std::string> readTar(const std::string& file, const EntryFn& each) {
    auto [f, oerr] = gopp::os::Open(file);
    if (oerr) return std::format("{}: {}", file, oerr.Error().str());
    struct Close {
        gopp::ptr<gopp::os::File> f;
        ~Close() { f->Close(); }
    } close{f};
    gopp::ptr<gopp::io::Reader> r = f;
    if (gzipped(file)) {
        auto [zr, zerr] = gopp::gzip::NewReader(f);
        if (zerr) return false;
        r = zr;
    }
    auto tr = gopp::tar::NewReader(r);
    bool first = true;
    for (;;) {
        auto [h, err] = tr->Next();
        if (err == gopp::io::EOF_) break;
        if (err) {
            if (first) return false;
            return std::format("{}: {}", file, err.Error().str());
        }
        first = false;
        if (auto e = each(h, *tr)) return *e;
    }
    return !first;
}

std::optional<std::string> writeStream(gopp::io::Reader& r, const std::string& to) {
    (void)gos::MkdirAll(filepath::Dir(to), 0777);
    auto [out, oerr] = gos::OpenFile(to, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
    if (oerr) return std::format("can't write {}", to);
    // As before, a write that fails isn't noticed here.
    bool written = true;
    std::array<gopp::byte, 65536> buf;
    for (;;) {
        auto [n, e] = r.Read(std::span<gopp::byte>(buf.data(), buf.size()));
        if (n > 0 && written) written = !out->Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))).second;
        if (e == gopp::io::EOF_) break;
        if (e) {
            out->Close();
            return e.Error().str();
        }
    }
    out->Close();
    return std::nullopt;
}

// How many symbolic links one walk below a root follows at most, as Linux
// limits a path's resolution; more names nothing (a cycle never ends).
constexpr int MaxLinkHops = 40;

// A walk below a root: the path it names, relative to the root, as real
// directories followed by parts that don't exist yet; or the link on the
// way that it can't go through, with why.
struct Walk {
    std::vector<std::string> parts;
    std::string link;  // set on failure: the link, as a prefix of the walked path
    std::string why;
    bool failed() const { return !why.empty(); }
};

// Walks the leading n parts below root as a container runtime applies a
// layer (DOCKER-001): a symbolic link on the way is gone through when it
// names a directory inside root, its target counted from root when
// absolute and from the link's directory otherwise, chains followed. The
// walk never leaves root: a ".." above root, a link that names nothing or
// no directory, or a chain longer than MaxLinkHops fails it, naming the
// link of parts it was going through. Every part it returns was a real
// directory when it looked (symlink_status, never following), or doesn't
// exist; only this job writes below root, one entry at a time, so what it
// returns is what the entry's write or removal then uses.
Walk walkBelow(const std::string& root, const std::vector<std::string>& parts, std::size_t n) {
    struct Step {
        std::string name;
        bool own;  // a part of the walked path, not of a link's target
    };
    std::deque<Step> todo;
    for (std::size_t k = 0; k < n && k < parts.size(); ++k) todo.push_back(Step{parts[k], true});
    Walk w;
    std::size_t own = 0;  // the walked path's parts taken so far
    std::string via;      // the link of the walked path being gone through
    int hops = 0;
    bool missing = false;  // a part doesn't exist: the rest goes below it
    auto fail = [&](std::string why) {
        w.link = via;
        w.why = std::move(why);
        return w;
    };
    while (!todo.empty()) {
        Step s = std::move(todo.front());
        todo.pop_front();
        if (s.own) ++own;
        if (s.name.empty() || s.name == ".") continue;
        if (s.name == "..") {
            // Only a link's target has "..": the walked path is normalized.
            if (w.parts.empty()) return fail("which leads outside rootfs/");
            w.parts.pop_back();
            continue;
        }
        if (missing) {
            w.parts.push_back(s.name);
            continue;
        }
        const std::string p = filepath::Join(root, join(w.parts, w.parts.size()), s.name).str();
        auto [st, serr] = gos::Lstat(p);
        if (!serr && (st->Mode() & gos::ModeSymlink)) {
            if (s.own) via = join(parts, own);
            if (++hops > MaxLinkHops) return fail("which names nothing: its links nest too deep or form a cycle");
            auto [linked, rerr] = filepath::Readlink(p);
            std::string target = linked.str();
            if (rerr || target.empty()) return fail("which names nothing");
            if (target.starts_with("/")) w.parts.clear();
            std::vector<Step> expanded;
            for (std::size_t k = 0; k <= target.size();) {
                std::size_t slash = target.find('/', k);
                if (slash == std::string::npos) slash = target.size();
                expanded.push_back(Step{target.substr(k, slash - k), false});
                k = slash + 1;
            }
            todo.insert(todo.begin(), expanded.begin(), expanded.end());
            continue;
        }
        if (!serr && st->IsDir()) {
            w.parts.push_back(s.name);
            continue;
        }
        // Nothing there, as std::filesystem's file_type::not_found: ENOENT or ENOTDIR.
        const bool notFound = serr && (gopp::errors::Is(serr, gos::ErrNotExist) || gopp::errors::Is(serr, gopp::syscall::ENOTDIR_));
        if (!s.own) return fail(notFound ? "which names nothing" : "which names no directory");
        // A part of the entry's own path that doesn't exist yet, or that
        // isn't a directory: created below, or failing to be, as before.
        missing = true;
        w.parts.push_back(s.name);
    }
    return w;
}

// Applies a layer to dir: its entries, and its whiteouts (DOCKER-001). An
// entry, a whiteout or a hard link's target below a symbolic link that an
// earlier entry or layer made goes through the link when it names a
// directory inside dir (walkBelow); a link that leads outside dir or names
// nothing fails the layer, naming it, the entry and the link, and nothing
// is written, removed or read outside dir. With relative, a link's
// absolute target is written as the relative target that names the same
// path counted from dir (CACHE-004: rule.oci.build's extract).
// With owners (0 or more), the entries keep their owners, uid and gid plus
// owners, and their whole modes, directories' too, and hard links are hard
// links: the lower directory of a RUN step, unpacked in its user namespace
// (DOCKER-004).
std::optional<std::string> applyLayer(const Layer& layer, const std::string& dir, bool relative, int owners = -1) {
    namespace tar = gopp::tar;
    auto own = [&](const std::string& path, const tar::Header& h) {
        if (owners < 0) return;
        (void)gos::Lchown(path, static_cast<int>(h.Uid) + owners, static_cast<int>(h.Gid) + owners);
        if (h.Typeflag != tar::TypeSymlink) (void)gos::Chmod(path, modeOf(h.Mode));
    };
    auto blocked = [&](const std::string& entry, const Walk& w) {
        return std::format("the layer {}: the entry \"{}\" is below the symbolic link \"{}\", {}", layer.digest, entry, w.link, w.why);
    };
    auto r = readTar(layer.file, [&](const tar::Header& h, gopp::io::Reader& body) -> std::optional<std::string> {
        auto parts = components(h.Name.str());
        if (parts.empty()) return std::nullopt;
        auto w = walkBelow(dir, parts, parts.size() - 1);
        if (w.failed()) return blocked(h.Name.str(), w);
        std::string base = parts.back();
        const std::string parent = filepath::Join(dir, join(w.parts, w.parts.size())).str();
        if (base == ".wh..wh..opq") {
            // RemoveAll removes a link itself, never what it names.
            auto [entries, rerr] = gos::ReadDir(parent);
            for (const auto& e : entries) (void)gos::RemoveAll(filepath::Join(parent, e->Name()));
            return std::nullopt;
        }
        if (base.starts_with(".wh.")) {
            // A link itself, never what it names; not joined, so that a
            // name of "." or ".." is refused rather than cleaned away.
            (void)gos::RemoveAll(parent + "/" + base.substr(4));
            return std::nullopt;
        }
        const std::string to = filepath::Join(parent, base).str();
        (void)gos::MkdirAll(parent, 0777);
        if (h.Typeflag == tar::TypeDir) {
            // A directory replaces anything else at its path, a link included.
            if (auto [fi, err] = gos::Lstat(to); err || !fi->IsDir()) (void)gos::RemoveAll(to);
            (void)gos::MkdirAll(to, 0777);
            own(to, h);
            return std::nullopt;
        }
        (void)gos::RemoveAll(to);
        if (h.Typeflag == tar::TypeSymlink) {
            std::string target = h.Linkname.str();
            // Counted from where the link lands, which a link on its way
            // may have moved.
            if (relative && target.starts_with("/")) {
                auto at = w.parts;
                at.push_back(base);
                target = cache::RelativeLinkTarget(join(at, at.size()), target);
            }
            (void)gos::Symlink(target, to);
            own(to, h);
            return std::nullopt;
        }
        if (h.Typeflag == tar::TypeLink) {
            auto target = components(h.Linkname.str());
            if (target.empty()) return std::nullopt;
            auto tw = walkBelow(dir, target, target.size() - 1);
            if (tw.failed()) return blocked(h.Name.str(), tw);
            const std::string from = filepath::Join(dir, join(tw.parts, tw.parts.size()), target.back()).str();
            // A hard link to a symbolic link is that link, never what it names.
            if (auto [fi, err] = gos::Lstat(from); !err && (fi->Mode() & gos::ModeSymlink)) {
                if (auto [linked, rerr] = filepath::Readlink(from); !rerr) (void)gos::Symlink(linked, to);
            } else if (!err && fi->Mode().IsRegular()) {
                if (owners < 0 || gos::Link(from, to)) (void)copyFile(from, to);
            }
            return std::nullopt;
        }
        if (h.Typeflag != tar::TypeReg && h.Typeflag != '\0') return std::nullopt;  // devices, fifos
        if (auto e = writeStream(body, to)) return std::format("{}: {}", h.Name.str(), *e);
        if (owners >= 0) {
            own(to, h);
            return std::nullopt;
        }
        if (gos::Chmod(to, modeOf(h.Mode))) (void)gos::Chmod(to, modeOf(h.Mode & 0777));
        return std::nullopt;
    });
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    return std::nullopt;
}

// The files and links below dir, relative to it, sorted; with emptyDirs
// also its empty directories, as an extracted rootfs/ keeps them
// (CACHE-005).
std::vector<std::string> listing(const std::string& dir, bool emptyDirs = false) {
    std::vector<std::string> out;
    bool root = true;
    // With a trailing slash, the root's Lstat follows a link, as a
    // directory iterator does. The walk ends at the first error.
    filepath::WalkDir(dir + "/", [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (root) {
            root = false;
            return nullptr;
        }
        gos::FileMode type = d->Type();
        const std::string p(path);
        if (type.IsRegular() || (type & gos::ModeSymlink) || (emptyDirs && type.IsDir() && cache::IsEmptyDirectory(p))) {
            out.push_back(filepath::Rel(dir, p).first.str());
        }
        return nullptr;
    });
    std::sort(out.begin(), out.end());
    return out;
}

// The stage's root file system, its layers applied in order; with
// relative, its links' absolute targets rewritten as relative (CACHE-004),
// which only the published rootfs/ is, never a stage root that COPY --from
// reads.
std::optional<std::string> materialize(State& s, const std::string& dir, bool relative = false) {
    if (!s.rootfs.empty()) return std::nullopt;
    (void)gos::MkdirAll(dir, 0777);
    for (const auto& l : s.layers) {
        if (auto e = applyLayer(l, dir, relative)) return e;
    }
    s.rootfs = dir;
    return std::nullopt;
}

// The paths of a stage as its layers leave them, relative to its root: each
// one's type, mode, owner and a link's target (no content).
using Tree = std::map<std::string, Entry>;

// A path of the tree with the symbolic links on its way followed within the
// root, an absolute target counted from the root, as Docker resolves a COPY
// or ADD destination; with last, the last component's link too. A cycle,
// or more than MaxLinkHops links, leaves the rest as it is.
std::string resolveIn(const Tree& t, const std::string& path, bool last) {
    auto parts = components(path);
    std::vector<std::string> todo(parts.rbegin(), parts.rend());  // next at the back
    std::vector<std::string> done;
    int hops = 0;
    while (!todo.empty()) {
        done.push_back(todo.back());
        todo.pop_back();
        if (todo.empty() && !last) break;
        auto it = t.find(join(done, done.size()));
        if (it == t.end() || it->second.type != 'l' || ++hops > MaxLinkHops) continue;
        done.pop_back();
        const std::string& link = it->second.link;
        auto target = components(link.starts_with("/") ? link : join(done, done.size()) + "/" + link);
        done.clear();
        todo.insert(todo.end(), target.rbegin(), target.rend());
    }
    return join(done, done.size());
}

// The tree with a layer applied: its entries, through the links of the
// tree, and its whiteouts.
void applyToTree(Tree& t, const Layer& layer) {
    namespace tar = gopp::tar;
    auto erase = [&](const std::string& p, bool self) {
        if (self) t.erase(p);
        const std::string below = p.empty() ? std::string() : p + "/";
        for (auto it = t.lower_bound(below); it != t.end() && it->first.starts_with(below);) it = t.erase(it);
    };
    (void)readTar(layer.file, [&](const tar::Header& h, gopp::io::Reader&) -> std::optional<std::string> {
        auto parts = components(h.Name.str());
        if (parts.empty()) return std::nullopt;
        const std::string base = parts.back();
        const std::string parent = resolveIn(t, join(parts, parts.size() - 1), true);
        const std::string path = parent.empty() ? base : parent + "/" + base;
        if (base == ".wh..wh..opq") {
            erase(parent, false);
            return std::nullopt;
        }
        if (base.starts_with(".wh.")) {
            erase(parent.empty() ? base.substr(4) : parent + "/" + base.substr(4), true);
            return std::nullopt;
        }
        Entry e;
        e.mode = static_cast<int>(h.Mode & 07777);
        e.uid = static_cast<int>(h.Uid);
        e.gid = static_cast<int>(h.Gid);
        if (h.Typeflag == tar::TypeDir) {
            e.type = 'd';
            if (auto it = t.find(path); it != t.end() && it->second.type != 'd') erase(path, true);
        } else {
            e.type = h.Typeflag == tar::TypeSymlink ? 'l' : 'f';
            if (e.type == 'l') e.link = h.Linkname.str();
            erase(path, true);
        }
        t[path] = e;
        return std::nullopt;
    });
}

// The directories above path, for a layer's entries: a directory the stage
// already has keeps its mode and owner.
void addParents(std::map<std::string, Entry>& entries, const std::string& path, const Tree* tree = nullptr) {
    auto parts = components(path);
    for (std::size_t k = 1; k < parts.size(); ++k) {
        std::string p = join(parts, k);
        if (entries.contains(p)) continue;
        Entry d{'d', 0755, 0, 0, {}, {}};
        if (tree) {
            if (auto it = tree->find(p); it != tree->end() && it->second.type == 'd') d = it->second;
        }
        entries[p] = d;
    }
}

// A path in the image: absolute, or relative to the working directory.
std::string imagePath(const std::string& p, const std::string& workdir) {
    std::string full = p.starts_with("/") ? p : (workdir.empty() ? "/" : workdir) + "/" + p;
    return join(components(full), components(full).size());
}

// The entry of a file of the context or of a stage.
std::optional<Entry> entryOf(const std::string& file, const Copy& c) {
    auto [st, serr] = gos::Lstat(file);
    if (serr) return std::nullopt;
    Entry e;
    if (st->Mode() & gos::ModeSymlink) {
        e.type = 'l';
        e.mode = 0777;
        e.link = gos::Readlink(file).first.str();
    } else {
        e.type = 'f';
        auto perms = static_cast<int>(static_cast<gopp::uint32>(st->Mode().Perm()));
        // The mode the fingerprint covers: executable or not.
        e.mode = (perms & 0111) ? 0755 : 0644;
        e.file = file;
    }
    if (c.chmod) e.mode = *c.chmod;
    if (c.owner) {
        e.uid = c.owner->first;
        e.gid = c.owner->second;
    }
    return e;
}

// What a COPY or ADD reads besides its source directory: the variables
// here-documents expand, and how ADD fetches URLs and git repositories
// (DOCKER-005).
struct CopyFrom {
    const Vars* vars = nullptr;
    const BuildInput* in = nullptr;
    // The stage's paths, for a destination that exists: none with --link,
    // which doesn't read the stage (DOCKER-005).
    const Tree* tree = nullptr;
};

// The last segment of a URL's path, without its query or fragment.
std::string urlFileName(const std::string& url) {
    std::string p = url.substr(0, url.find_first_of("?#"));
    auto scheme = p.find("://");
    std::string path = scheme == std::string::npos ? p : p.substr(scheme + 3);
    auto slash = path.find('/');
    path = slash == std::string::npos ? std::string() : path.substr(slash);
    while (path.ends_with("/")) path.pop_back();
    std::string name = path.substr(path.rfind('/') + 1);
    return name.empty() ? std::string("index.html") : name;
}

// The layer of a COPY or ADD.
std::variant<std::map<std::string, Entry>, std::string> copyEntries(const std::string& keyword, const Copy& c, const std::string& srcDir,
                                                                     const std::vector<std::string>& files, const std::string& workdir, const std::string& tmp,
                                                                     const CopyFrom& more = {}) {
    std::map<std::string, Entry> entries;
    bool destDir = c.dest.ends_with("/") || c.sources.size() > 1 || std::any_of(c.sources.begin(), c.sources.end(), hasWildcard) || c.dest == ".";
    std::string dest = imagePath(c.dest, workdir);
    // A destination the stage has as a directory, or a link to one, takes
    // the sources into it with or without a trailing slash, as in Docker;
    // the links on the way to it are followed, never replaced.
    if (more.tree) {
        const std::string resolved = resolveIn(*more.tree, dest, true);
        if (auto it = more.tree->find(resolved); it != more.tree->end() && it->second.type == 'd') {
            destDir = true;
            dest = resolved;
        } else {
            dest = resolveIn(*more.tree, dest, false);
        }
    }
    if (dest.empty()) destDir = true;  // the root
    int tarCount = 0;
    auto owned = [&](Entry e) {
        if (c.owner) {
            e.uid = c.owner->first;
            e.gid = c.owner->second;
        }
        return e;
    };
    auto put = [&](const std::string& to, const Entry& e) {
        addParents(entries, to, more.tree);
        entries[to] = e;
    };
    for (std::size_t si = 0; si < c.sources.size(); ++si) {
        const std::string& src = c.sources[si];
        // A here-document: a file of its text (DOCKER-005).
        if (auto h = c.heredocs.find(src); h != c.heredocs.end()) {
            (void)gos::MkdirAll(tmp, 0777);
            const std::string file = filepath::Join(tmp, std::format("heredoc-{}", si)).str();
            std::string text = h->second.expand && more.vars ? expand(h->second.body, *more.vars) : h->second.body;
            if (auto err = gos::WriteFile(file, text, 0644)) return std::format("can't write {}: {}", file, errorText(err));
            Entry e = owned(Entry{'f', c.chmod.value_or(0644), 0, 0, file, {}});
            put(destDir ? (dest.empty() ? h->second.name : dest + "/" + h->second.name) : dest, e);
            continue;
        }
        // A git repository at a commit, which Jolt checks out (DOCKER-005,
        // DOWNLOAD-002): its files below the destination.
        if (keyword == "ADD" && isGitSource(src)) {
            if (!more.in || !more.in->checkout) return std::format("ADD {}: Jolt can't fetch a git repository here", src);
            GitSource g = gitSource(src);
            const std::string dir = filepath::Join(tmp, std::format("git-{}", si)).str();
            (void)gos::MkdirAll(tmp, 0777);
            if (auto e = more.in->checkout(g.url, g.commit, c.keepGitDir, dir)) return std::format("ADD {}: {}", src, *e);
            std::string root = g.dir.empty() ? dir : filepath::Join(dir, g.dir).str();
            for (const auto& f : listing(root)) {
                if (excludedBy(c.exclude, f, "")) continue;
                auto e = entryOf(filepath::Join(root, f).str(), c);
                if (!e) return std::format("ADD {}: {} can't be read", src, f);
                put(dest.empty() ? f : dest + "/" + f, *e);
            }
            continue;
        }
        // A URL, which Jolt fetches and checks against --checksum
        // (DOCKER-005, DOWNLOAD-001); mode 600, as in Docker.
        if (keyword == "ADD" && isUrlSource(src)) {
            if (!more.in || !more.in->fetch) return std::format("ADD {}: Jolt can't fetch a URL here", src);
            (void)gos::MkdirAll(tmp, 0777);
            const std::string file = filepath::Join(tmp, std::format("url-{}", si)).str();
            if (auto e = more.in->fetch(src, c.checksum, file)) return std::format("ADD {}: {}", src, *e);
            Entry e = owned(Entry{'f', c.chmod.value_or(0600), 0, 0, file, {}});
            put(destDir ? (dest.empty() ? urlFileName(src) : dest + "/" + urlFileName(src)) : dest, e);
            continue;
        }
        auto ms = match(src, files);
        if (ms.empty()) return std::format("{} {}: the source matches no file", keyword, src);
        std::erase_if(ms, [&](const Match& m) { return excludedBy(c.exclude, m.file, m.root); });
        for (const auto& m : ms) {
            const std::string file = filepath::Join(srcDir, m.file).str();
            std::string to;
            if (c.parents) {
                // --parents keeps the source's path below the destination.
                to = dest.empty() ? m.file : dest + "/" + m.file;
            } else if (m.root == m.file) {
                std::string name = filepath::Base(m.file).str();
                // ADD unpacks a local tar archive into the destination.
                if (keyword == "ADD") {
                    if (auto [fi, serr] = gos::Stat(file); !serr && fi->Mode().IsRegular()) {
                        std::map<std::string, Entry> unpacked;
                        const std::string dir = filepath::Join(tmp, std::format("add-{}", tarCount++)).str();
                        auto r = readTar(file, [&](const gopp::tar::Header& h, gopp::io::Reader& body) -> std::optional<std::string> {
                            auto parts = components(h.Name.str());
                            if (parts.empty()) return std::nullopt;
                            std::string rel = join(parts, parts.size());
                            std::string at = dest.empty() ? rel : dest + "/" + rel;
                            Entry e;
                            e.mode = static_cast<int>(h.Mode & 07777);
                            if (c.chmod) e.mode = *c.chmod;
                            if (c.owner) {
                                e.uid = c.owner->first;
                                e.gid = c.owner->second;
                            }
                            if (h.Typeflag == gopp::tar::TypeDir) {
                                e.type = 'd';
                            } else if (h.Typeflag == gopp::tar::TypeSymlink) {
                                e.type = 'l';
                                e.link = h.Linkname.str();
                            } else if (h.Typeflag == gopp::tar::TypeReg || h.Typeflag == '\0') {
                                e.type = 'f';
                                e.file = filepath::Join(dir, rel).str();
                                if (auto we = writeStream(body, e.file)) return *we;
                            } else {
                                return std::nullopt;
                            }
                            unpacked[at] = e;
                            return std::nullopt;
                        });
                        if (auto* e = std::get_if<std::string>(&r)) return *e;
                        if (std::get<bool>(r)) {
                            for (auto& [p, e] : unpacked) put(p, e);
                            continue;
                        }
                    }
                }
                to = destDir ? (dest.empty() ? name : dest + "/" + name) : dest;
            } else {
                std::string rel = m.root.empty() ? m.file : m.file.substr(m.root.size() + 1);
                to = dest.empty() ? rel : dest + "/" + rel;
            }
            auto e = entryOf(file, c);
            if (!e) return std::format("{} {}: {} can't be read", keyword, src, m.file);
            put(to, *e);
        }
    }
    // The directories the instruction creates take its owner and mode; those
    // the stage has keep theirs.
    for (auto& [p, e] : entries) {
        if (e.type != 'd') continue;
        if (more.tree) {
            if (auto it = more.tree->find(p); it != more.tree->end() && it->second.type == 'd') continue;
        }
        if (c.owner) {
            e.uid = c.owner->first;
            e.gid = c.owner->second;
        }
    }
    return entries;
}

// The layers merged into one, as applying them in order leaves the files
// (DOCKER-005: squash): each path's last entry, a whiteout where a layer
// removed what the layers below them may hold, and an opaque directory where
// a removed directory was made again; sorted, every time 0. tmp holds the
// files' contents meanwhile.
std::variant<Layer, std::string> squashLayers(const std::vector<Layer>& layers, const std::string& file, const std::string& tmp) {
    namespace tar = gopp::tar;
    struct Rec {
        tar::Header h;
        std::string data;  // a regular file's content, in tmp
    };
    // By path; a directory's opaque marker is <dir>/\x01, before its entries.
    std::map<std::string, Rec> recs;
    auto erase = [&](const std::string& p) {
        recs.erase(p);
        const std::string below = p.empty() ? std::string() : p + "/";
        for (auto it = recs.lower_bound(below); it != recs.end() && it->first.starts_with(below);) it = recs.erase(it);
    };
    auto marker = [](const std::string& name) {
        tar::Header h;
        h.Name = gopp::string(name);
        h.Typeflag = tar::TypeReg;
        h.Mode = 0644;
        return Rec{h, {}};
    };
    if (auto err = gos::MkdirAll(tmp, 0777)) return std::format("can't create {}: {}", tmp, errorText(err));
    int count = 0;
    for (const auto& l : layers) {
        auto r = readTar(l.file, [&](const tar::Header& h, gopp::io::Reader& body) -> std::optional<std::string> {
            auto parts = components(h.Name.str());
            if (parts.empty()) return std::nullopt;
            const std::string base = parts.back(), parent = join(parts, parts.size() - 1), path = join(parts, parts.size());
            const std::string in = parent.empty() ? std::string() : parent + "/";
            if (base == ".wh..wh..opq") {
                erase(parent);
                recs[in + "\x01"] = marker(in + ".wh..wh..opq");
                return std::nullopt;
            }
            if (base.starts_with(".wh.")) {
                erase(in + base.substr(4));
                recs[in + base] = marker(path);
                return std::nullopt;
            }
            // What a layer below removed and this one makes again.
            const bool removed = recs.erase(in + ".wh." + base) > 0;
            Rec rec{h, {}};
            if (h.Typeflag == tar::TypeDir) {
                if (auto it = recs.find(path); it == recs.end() || it->second.h.Typeflag != tar::TypeDir) erase(path);
                if (removed) recs[path + "/\x01"] = marker(path + "/.wh..wh..opq");
            } else {
                erase(path);
                if (h.Typeflag == tar::TypeReg || h.Typeflag == '\0') {
                    rec.data = filepath::Join(tmp, std::format("{}", count++)).str();
                    if (auto e = writeStream(body, rec.data)) return std::format("{}: {}", h.Name.str(), *e);
                }
            }
            recs[path] = std::move(rec);
            return std::nullopt;
        });
        if (auto* e = std::get_if<std::string>(&r)) return std::format("the layer {}: {}", l.digest, *e);
    }
    auto [f, err] = gos::Create(file);
    if (err) return std::format("{}: {}", file, err.Error().str());
    auto tw = tar::NewWriter(f);
    for (auto& [key, rec] : recs) {
        tar::Header h = rec.h;
        std::string name = h.Name.str();
        if (rec.h.Typeflag == tar::TypeDir) {
            auto parts = components(name);
            h.Name = gopp::string(join(parts, parts.size()) + "/");
        } else {
            auto parts = components(name);
            h.Name = gopp::string(join(parts, parts.size()));
        }
        h.ModTime = gopp::time::Unix(0, 0);
        h.AccessTime = gopp::time::Time{};
        h.ChangeTime = gopp::time::Time{};
        h.Format = tar::FormatPAX;
        h.Size = 0;
        // Of the PAX records, the extended attributes only: the header's
        // fields give the rest.
        std::erase_if(h.PAXRecords, [](const auto& kv) { return !kv.first.str().starts_with("SCHILY.xattr."); });
        if (!rec.data.empty()) {
            auto [size, serr] = fileSize(rec.data);
            if (serr) return std::format("{}: {}", rec.data, errorText(serr));
            h.Size = size;
        }
        if (auto we = tw->WriteHeader(h)) return std::format("can't write {} in a layer: {}", name, we.Error().str());
        if (rec.data.empty()) continue;
        if (auto we = eachChunk(rec.data, [&](std::span<const gopp::byte> got) { return tw->Write(got).second; })) {
            return std::format("can't write {} in a layer: {}", name, we.Error().str());
        }
    }
    if (auto ce = tw->Close()) return std::format("can't write {}: {}", file, ce.Error().str());
    if (auto ce = f->Close()) return std::format("can't write {}: {}", file, ce.Error().str());
    Layer out;
    out.file = file;
    out.digest = out.diffId = sha256File(file);
    out.mediaType = OciLayer;
    out.size = fileSize(file).first;
    return out;
}

// The text of a file of the stage, path relative to its root, as its layers
// leave it, or nothing if they don't hold it (DOCKER-005: --chown by name).
std::optional<std::string> fileInLayers(const std::vector<Layer>& layers, const std::string& path) {
    namespace tar = gopp::tar;
    const auto want = components(path);
    const std::string dir = join(want, want.size() - 1), base = want.back();
    std::optional<std::string> text;
    for (const auto& l : layers) {
        (void)readTar(l.file, [&](const tar::Header& h, gopp::io::Reader& body) -> std::optional<std::string> {
            auto parts = components(h.Name.str());
            if (parts.empty()) return std::nullopt;
            std::string name = parts.back();
            std::string parent = join(parts, parts.size() - 1);
            std::string full = join(parts, parts.size());
            // Whiteouts of the file, or of a directory above it.
            if (name == ".wh..wh..opq" && (dir == parent || dir.starts_with(parent + "/") || parent.empty())) {
                text.reset();
            } else if (name.starts_with(".wh.")) {
                std::string gone = parent.empty() ? name.substr(4) : parent + "/" + name.substr(4);
                if (gone == path || path.starts_with(gone + "/")) text.reset();
            } else if (full == path && (h.Typeflag == tar::TypeReg || h.Typeflag == '\0')) {
                auto [data, err] = gopp::io::ReadAll(body);
                if (!err) text = std::string(gopp::asStringView(data));
            } else if (full == path) {
                text.reset();
            }
            return std::nullopt;
        });
    }
    return text;
}

// The uid or gid of a name in an /etc/passwd or /etc/group text, and for a
// user, its primary group.
std::optional<std::pair<int, int>> idEntry(const std::optional<std::string>& text, const std::string& name) {
    if (!text) return std::nullopt;
    std::istringstream in(*text);
    for (std::string l; std::getline(in, l);) {
        std::vector<std::string> f;
        for (std::size_t k = 0; k <= l.size();) {
            std::size_t c = l.find(':', k);
            if (c == std::string::npos) c = l.size();
            f.push_back(l.substr(k, c - k));
            k = c + 1;
        }
        if (f.size() < 3 || f[0] != name) continue;
        auto id = number(f[2]);
        if (!id) continue;
        auto group = f.size() > 3 ? number(f[3]) : std::nullopt;
        return std::pair{*id, group.value_or(*id)};
    }
    return std::nullopt;
}

// --chown's user and group as numbers, names resolved through the stage's
// /etc/passwd and /etc/group (DOCKER-005); a number alone is its group too.
std::variant<std::pair<int, int>, std::string> resolveOwner(const std::string& keyword, const std::string& spec, const std::vector<Layer>& layers) {
    auto colon = spec.find(':');
    std::string user = spec.substr(0, colon), group = colon == std::string::npos ? std::string() : spec.substr(colon + 1);
    std::optional<std::string> passwd, groups;
    int uid = 0, gid = 0;
    if (auto n = number(user)) {
        uid = gid = *n;
    } else {
        passwd = fileInLayers(layers, "etc/passwd");
        auto e = idEntry(passwd, user);
        if (!e) return std::format("{} --chown={}: the stage has no user \"{}\" in /etc/passwd", keyword, spec, user);
        uid = e->first;
        gid = e->second;
    }
    if (!group.empty()) {
        if (auto n = number(group)) {
            gid = *n;
        } else {
            groups = fileInLayers(layers, "etc/group");
            auto e = idEntry(groups, group);
            if (!e) return std::format("{} --chown={}: the stage has no group \"{}\" in /etc/group", keyword, spec, group);
            gid = e->first;
        }
    }
    return std::pair{uid, gid};
}

json::Value::array stringsValue(const std::vector<std::string>& v) {
    json::Value::array out;
    for (const auto& s : v) out.push_back(json::Value(gopp::string(s)));
    return out;
}

json::Value& member(json::Value& o, const char* key) { return o[key]; }

void setEnv(json::Value& config, const std::string& key, const std::string& value) {
    json::Value& env = member(config, "Env");
    if (!env.IsArray()) env = json::Value(json::Value::array{});
    std::string entry = key + "=" + value;
    for (auto& e : env.AsArray()) {
        if (e.IsString() && e.AsString().str().starts_with(key + "=")) {
            e = json::Value(gopp::string(entry));
            return;
        }
    }
    env.AsArray().push_back(json::Value(gopp::string(entry)));
}

std::string mediaTypeOf(const std::string& t) {
    if (t == "application/vnd.docker.image.rootfs.diff.tar.gzip") return OciLayerGzip;
    if (t == "application/vnd.docker.image.rootfs.diff.tar") return OciLayer;
    return t.empty() ? std::string(OciLayerGzip) : t;
}

std::string marshal(const json::Value& v) {
    auto [b, err] = json::Marshal(v);
    return std::string(gopp::asStringView(b));
}

// The state of a base image from its archive.
std::variant<State, std::string> baseState(const std::string& archive, const std::string& dir, const std::string& platform = "") {
    auto img = UnpackImage(archive, dir, platform);
    if (auto* e = std::get_if<std::string>(&img)) return *e;
    const Image& im = std::get<Image>(img);
    State s;
    // What can't be read isn't JSON.
    auto [data, rerr] = gos::ReadFile(filepath::Join(im.blobs, HexPart(im.parts[0].digest)));
    (void)rerr;
    json::Value cfg;
    if (json::Unmarshal(gopp::asStringView(data), &cfg) || !cfg.IsObject()) return std::format("{}: its image config isn't JSON", archive);
    if (cfg["config"].IsObject()) s.config = cfg["config"];
    const json::Value& diffIds = cfg["rootfs"]["diff_ids"];
    for (std::size_t k = 1; k < im.parts.size(); ++k) {
        Layer l;
        l.digest = im.parts[k].digest;
        l.size = im.parts[k].size;
        l.mediaType = mediaTypeOf(im.parts[k].mediaType);
        l.file = filepath::Join(im.blobs, HexPart(l.digest)).str();
        l.diffId = diffIds.IsArray() && k - 1 < diffIds.size() && diffIds[k - 1].IsString() ? diffIds[k - 1].AsString().str() : l.digest;
        s.layers.push_back(l);
    }
    if (cfg["history"].IsArray()) s.history = cfg["history"].AsArray();
    if (cfg["author"].IsString()) s.author = cfg["author"].AsString().str();
    // The base image's environment is the variables its instructions see.
    const json::Value& config = s.config;
    if (config["Env"].IsArray()) {
        for (const auto& e : config["Env"].AsArray()) {
            if (!e.IsString()) continue;
            std::string kv = e.AsString().str();
            auto eq = kv.find('=');
            if (eq != std::string::npos) s.vars[kv.substr(0, eq)] = kv.substr(eq + 1);
        }
    }
    return s;
}

}  // namespace

namespace {

// Executes the stages the job builds into states: its one stage, reading
// the results of the stages it depends on; or every stage the target
// needs. With stopAt, the job's stage stops before that instruction, a RUN
// step's, and *stopped is the stage as it is then (DOCKER-004).
std::optional<DockerfileError> runStages(const BuildJob& job, const Plan& plan, const BuildInput& in, std::map<std::size_t, State>& states,
                                         std::optional<std::size_t> stopAt = std::nullopt, State* stopped = nullptr) {
    const Vars globals = globalArgs(plan.global_args, job);
    // The context's files that .dockerignore doesn't exclude (DOCKER-005).
    const std::vector<std::string> contextFiles = Unignored(listing(in.context), in.ignore);
    int layerCount = 0;
    // The stages the job builds: its one stage, reading the results of the
    // stages it depends on; or every stage the target needs.
    std::vector<std::size_t> todo = plan.built;
    if (job.stage) {
        todo = {*job.stage};
        for (const auto& [d, archive] : in.stages) {
            auto b = baseState(archive, filepath::Join(in.tmp, std::format("stage-in-{}", d)).str());
            if (auto* e = std::get_if<std::string>(&b)) return DockerfileError{plan.stages.at(d).line, *e};
            states[d] = std::get<State>(std::move(b));
            states[d].vars.clear();
        }
    }
    for (std::size_t k : todo) {
        const Stage& stage = plan.stages[k];
        std::string from = expand(stage.from, globals);
        State s;
        if (auto st = stageNamed(plan.stages, k, from)) {
            if (!states.contains(*st)) return DockerfileError{stage.line, std::format("FROM {}: the stage's result isn't there", from)};
            s = states.at(*st);
            s.rootfs.clear();
            // A stage sees the environment of the stage it starts from, not its ARGs.
            s.vars.clear();
            const json::Value& sc = s.config;
            if (sc["Env"].IsArray()) {
                for (const auto& e : sc["Env"].AsArray()) {
                    if (!e.IsString()) continue;
                    std::string kv = e.AsString().str();
                    auto eq = kv.find('=');
                    if (eq != std::string::npos) s.vars[kv.substr(0, eq)] = kv.substr(eq + 1);
                }
            }
        } else if (lower(from) != "scratch") {
            auto base = in.bases.find(from);
            if (base == in.bases.end()) return DockerfileError{stage.line, std::format("FROM {}: no dependency provides the image \"{}\"", from, from)};
            auto b = baseState(base->second, filepath::Join(in.tmp, std::format("base-{}", k)).str(), stage.platform);
            if (auto* e = std::get_if<std::string>(&b)) return DockerfileError{stage.line, *e};
            s = std::get<State>(std::move(b));
            // Its ONBUILD triggers run as the plan put them after the FROM,
            // from the dependency's declaration: an image whose triggers the
            // build didn't know when it was planned can't be built on
            // (DOCKER-005).
            std::vector<std::string> recorded;
            const json::Value& config = s.config;
            if (config["OnBuild"].IsArray()) {
                for (const auto& t : config["OnBuild"].AsArray()) recorded.push_back(t.IsString() ? trim(t.AsString().str()) : std::string());
            }
            std::vector<std::string> planned;
            if (auto it = job.onbuild.find(from); it != job.onbuild.end()) {
                for (const auto& t : it->second) planned.push_back(trim(t));
            }
            if (recorded != planned) {
                std::string list;
                for (const auto& t : recorded) list += (list.empty() ? "\"" : ", \"") + t + "\"";
                return DockerfileError{stage.line, std::format("FROM {}: the image has the ONBUILD triggers {}, which Jolt knows before the build only for "
                                                               "an image rule.oci.build builds; build on an image without them",
                                                               from, list)};
            }
        }
        // The image keeps no trigger of its base (DOCKER-005).
        if (s.config.IsObject()) s.config.AsObject().erase(gopp::string("OnBuild"));
        s.base_layers = s.layers.size();
        s.base_history = s.history.size();
        auto history = [&](const Instruction& ins, bool empty) {
            json::Value h(json::Value::object{});
            h["created"] = json::Value(epoch);
            h["created_by"] = json::Value(gopp::string(ins.keyword + " " + ins.args));
            if (empty) h["empty_layer"] = json::Value(true);
            s.history.push_back(h);
        };
        s.args.clear();
        for (std::size_t idx = 0; idx < stage.instructions.size(); ++idx) {
            const Instruction& ins = stage.instructions[idx];
            if (stopAt && k == todo.back() && idx == *stopAt) {
                if (stopped) *stopped = s;
                return std::nullopt;
            }
            const std::string& kw = ins.keyword;
            const json::Value& current = s.config;
            std::string workdir = current["WorkingDir"].IsString() ? current["WorkingDir"].AsString().str() : std::string();
            if (kw == "ARG") {
                stageArg(ins.args, job, globals, s.vars);
                std::string t = trim(ins.args);
                std::string name = trim(t.substr(0, t.find('=')));
                s.args[name] = s.vars[name];
                history(ins, true);
            } else if (kw == "RUN") {
                // The step's layer, which its oci.run job made (DOCKER-004).
                auto it = in.runs.find(idx);
                if (it == in.runs.end()) return DockerfileError{ins.line, "the layer of the RUN step isn't there"};
                Layer l;
                l.file = it->second;
                l.digest = l.diffId = sha256File(l.file);
                l.mediaType = OciLayer;
                l.size = fileSize(l.file).first;
                s.layers.push_back(l);
                history(ins, false);
            } else if (kw == "ENV") {
                auto kv = keyValues(ins.args, s.vars, true);
                if (!kv) return DockerfileError{ins.line, "ENV takes KEY=VALUE pairs"};
                for (const auto& [key, v] : *kv) {
                    setEnv(s.config, key, v);
                    s.vars[key] = v;
                }
                history(ins, true);
            } else if (kw == "LABEL") {
                auto kv = keyValues(ins.args, s.vars, false);
                if (!kv) return DockerfileError{ins.line, "LABEL takes KEY=VALUE pairs"};
                json::Value& labels = member(s.config, "Labels");
                if (!labels.IsObject()) labels = json::Value(json::Value::object{});
                for (const auto& [key, v] : *kv) labels[key] = json::Value(gopp::string(v));
                history(ins, true);
            } else if (kw == "WORKDIR") {
                auto ws = words(ins.args, s.vars);
                std::string p = ws.empty() ? std::string() : ws[0];
                s.config["WorkingDir"] = json::Value(gopp::string("/" + imagePath(p, workdir)));
                history(ins, true);
            } else if (kw == "USER") {
                auto ws = words(ins.args, s.vars);
                s.config["User"] = json::Value(gopp::string(ws.empty() ? std::string() : ws[0]));
                history(ins, true);
            } else if (kw == "ENTRYPOINT" || kw == "CMD") {
                auto a = jsonArray(ins.args);
                // The shell form runs in the SHELL in effect (DOCKER-005).
                std::vector<std::string> cmd = {"/bin/sh", "-c"};
                if (current["Shell"].IsArray() && current["Shell"].size() > 0) {
                    cmd.clear();
                    for (const auto& x : current["Shell"].AsArray()) cmd.push_back(x.IsString() ? x.AsString().str() : std::string());
                }
                if (a) cmd = *a;
                else cmd.push_back(ins.args);
                s.config[kw == "CMD" ? "Cmd" : "Entrypoint"] = json::Value(stringsValue(cmd));
                // A new entrypoint drops the command the base image had.
                if (kw == "ENTRYPOINT") s.config.AsObject().erase(gopp::string("Cmd"));
                history(ins, true);
            } else if (kw == "EXPOSE") {
                json::Value& ports = member(s.config, "ExposedPorts");
                if (!ports.IsObject()) ports = json::Value(json::Value::object{});
                for (auto p : words(ins.args, s.vars)) {
                    if (p.find('/') == std::string::npos) p += "/tcp";
                    ports[p] = json::Value(json::Value::object{});
                }
                history(ins, true);
            } else if (kw == "VOLUME") {
                json::Value& vols = member(s.config, "Volumes");
                if (!vols.IsObject()) vols = json::Value(json::Value::object{});
                auto a = jsonArray(ins.args);
                for (const auto& v : a ? *a : words(ins.args, s.vars)) vols[v] = json::Value(json::Value::object{});
                history(ins, true);
            } else if (kw == "SHELL") {
                auto a = jsonArray(ins.args);
                if (!a || a->empty()) return DockerfileError{ins.line, "SHELL takes a JSON array of strings"};
                s.config["Shell"] = json::Value(stringsValue(*a));
                history(ins, true);
            } else if (kw == "HEALTHCHECK") {
                auto h = healthcheck(ins.args);
                if (auto* e = std::get_if<std::string>(&h)) return DockerfileError{ins.line, *e};
                s.config["Healthcheck"] = std::get<json::Value>(std::move(h));
                history(ins, true);
            } else if (kw == "ONBUILD") {
                json::Value& triggers = member(s.config, "OnBuild");
                if (!triggers.IsArray()) triggers = json::Value(json::Value::array{});
                triggers.AsArray().push_back(json::Value(gopp::string(trim(ins.args))));
                history(ins, true);
            } else if (kw == "MAINTAINER") {
                s.author = trim(ins.args);
                history(ins, true);
            } else if (kw == "STOPSIGNAL") {
                auto ws = words(ins.args, s.vars);
                s.config["StopSignal"] = json::Value(gopp::string(ws.empty() ? std::string() : ws[0]));
                history(ins, true);
            } else if (kw == "COPY" || kw == "ADD") {
                auto c = parseCopy(kw, ins.args, s.vars, ins.heredocs);
                if (auto* e = std::get_if<std::string>(&c)) return DockerfileError{ins.line, *e};
                Copy& cp = std::get<Copy>(c);
                if (!cp.chown.empty()) {
                    auto owner = resolveOwner(kw, cp.chown, s.layers);
                    if (auto* e = std::get_if<std::string>(&owner)) return DockerfileError{ins.line, *e};
                    cp.owner = std::get<std::pair<int, int>>(owner);
                }
                std::string srcDir = in.context;
                std::vector<std::string> files = contextFiles;
                if (!cp.from.empty()) {
                    auto st = stageNamed(plan.stages, k, cp.from);
                    if (!st || !states.contains(*st)) return DockerfileError{ins.line, std::format("COPY --from={} names no earlier stage", cp.from)};
                    State& other = states.at(*st);
                    if (auto e = materialize(other, filepath::Join(in.tmp, std::format("stage-{}", *st)).str())) return DockerfileError{ins.line, *e};
                    srcDir = other.rootfs;
                    files = listing(srcDir);
                }
                // The stage's paths so far, for the destination (--link
                // reads nothing of the stage).
                const Tree* tree = nullptr;
                if (!cp.link) {
                    for (; s.tree_layers < s.layers.size(); ++s.tree_layers) applyToTree(s.tree, s.layers[s.tree_layers]);
                    tree = &s.tree;
                }
                auto entries = copyEntries(kw, cp, srcDir, files, workdir, filepath::Join(in.tmp, std::format("layer-{}", layerCount)).str(),
                                           CopyFrom{&s.vars, &in, tree});
                if (auto* e = std::get_if<std::string>(&entries)) return DockerfileError{ins.line, *e};
                auto layer = writeLayer(std::get<std::map<std::string, Entry>>(entries), filepath::Join(in.tmp, std::format("layer-{}.tar", layerCount++)).str());
                if (auto* e = std::get_if<std::string>(&layer)) return DockerfileError{ins.line, *e};
                s.layers.push_back(std::get<Layer>(layer));
                history(ins, false);
            } else {
                return DockerfileError{ins.line, std::format("{} isn't supported", kw)};
            }
        }
        states[k] = std::move(s);
    }
    if (stopAt) return DockerfileError{0, std::format("the stage has no instruction {}", *stopAt)};
    return std::nullopt;
}

}  // namespace

std::variant<std::vector<std::string>, DockerfileError> Build(const BuildJob& job, const Plan& plan, const BuildInput& in) {
    std::map<std::size_t, State> states;
    if (auto e = runStages(job, plan, in, states)) return *e;
    const std::size_t built = job.stage ? *job.stage : plan.built.back();
    const bool target = built == plan.target;
    State& image = states.at(built);

    // squash: the layers the target stage adds on its base merged into one,
    // the history's entries of those that added a layer marked empty but
    // the last (DOCKER-005).
    if (target && job.squash && image.layers.size() > image.base_layers + 1) {
        std::vector<Layer> own(image.layers.begin() + static_cast<std::ptrdiff_t>(image.base_layers), image.layers.end());
        auto merged = squashLayers(own, filepath::Join(in.tmp, "squashed.tar").str(), filepath::Join(in.tmp, "squash").str());
        if (auto* e = std::get_if<std::string>(&merged)) return DockerfileError{0, *e};
        image.layers.resize(image.base_layers);
        image.layers.push_back(std::get<Layer>(std::move(merged)));
        auto empty = [&](std::size_t k) {
            const json::Value& h = image.history[k];
            return h["empty_layer"].IsBool() && h["empty_layer"].AsBool();
        };
        std::optional<std::size_t> last;
        for (std::size_t k = image.base_history; k < image.history.size(); ++k) {
            if (!empty(k)) last = k;
        }
        for (std::size_t k = image.base_history; k < image.history.size(); ++k) {
            if (k != last && !empty(k)) image.history[k]["empty_layer"] = json::Value(true);
        }
    }

    // Its configuration: the platform, the labels the task sets, zero times.
    for (const auto& [key, v] : target ? job.labels : std::map<std::string, std::string>{}) {
        json::Value& labels = member(image.config, "Labels");
        if (!labels.IsObject()) labels = json::Value(json::Value::object{});
        labels[key] = json::Value(gopp::string(v));
    }
    const std::string& platform = plan.stages.at(built).platform.empty() ? job.platform : plan.stages.at(built).platform;
    std::string os = platform.substr(0, platform.find('/'));
    std::string rest = platform.substr(platform.find('/') + 1);
    std::string arch = rest.substr(0, rest.find('/'));
    std::string variant = rest.find('/') == std::string::npos ? std::string() : rest.substr(rest.find('/') + 1);
    json::Value cfg(json::Value::object{});
    cfg["created"] = json::Value(epoch);
    if (!image.author.empty()) cfg["author"] = json::Value(gopp::string(image.author));
    cfg["architecture"] = json::Value(gopp::string(arch));
    cfg["os"] = json::Value(gopp::string(os));
    if (!variant.empty()) cfg["variant"] = json::Value(gopp::string(variant));
    cfg["config"] = image.config;
    json::Value rootfs(json::Value::object{});
    rootfs["type"] = json::Value("layers");
    json::Value::array diffIds;
    for (const auto& l : image.layers) diffIds.push_back(json::Value(gopp::string(l.diffId)));
    rootfs["diff_ids"] = json::Value(std::move(diffIds));
    cfg["rootfs"] = rootfs;
    cfg["history"] = json::Value(image.history);
    std::string configBytes = marshal(cfg);
    std::string configDigest = DigestOf(configBytes);

    json::Value manifest(json::Value::object{});
    manifest["schemaVersion"] = json::Value(2);
    manifest["mediaType"] = json::Value(OciManifest);
    json::Value cd(json::Value::object{});
    cd["mediaType"] = json::Value(OciConfig);
    cd["digest"] = json::Value(gopp::string(configDigest));
    cd["size"] = json::Value(static_cast<double>(configBytes.size()));
    manifest["config"] = cd;
    json::Value::array layers;
    std::vector<ArchiveBlob> blobs{ArchiveBlob{configDigest, {}, configBytes}};
    for (const auto& l : image.layers) {
        json::Value d(json::Value::object{});
        d["mediaType"] = json::Value(gopp::string(l.mediaType));
        d["digest"] = json::Value(gopp::string(l.digest));
        d["size"] = json::Value(static_cast<double>(l.size));
        layers.push_back(d);
        blobs.push_back(ArchiveBlob{l.digest, l.file, std::nullopt});
    }
    manifest["layers"] = json::Value(std::move(layers));
    if (target && !job.annotations.empty()) {
        json::Value a(json::Value::object{});
        for (const auto& [key, v] : job.annotations) a[key] = json::Value(gopp::string(v));
        manifest["annotations"] = a;
    }
    Document doc;
    doc.bytes = marshal(manifest);
    doc.mediaType = OciManifest;
    std::string digest = DigestOf(doc.bytes);

    const std::vector<std::string>& outputs = in.outputs;
    if (outputs.size() != (target && !job.index_member ? 2u : 1u)) return DockerfileError{0, "the job's outputs aren't those of its stage"};
    std::vector<std::string> written;
    // A stage another reads, or one platform's image of an index
    // (DOCKER-006), which the index job reads.
    if (!target || job.index_member) {
        // A stage the target reads: its result, for the stages that read it.
        if (auto e = WriteArchive(filepath::Join(in.out, outputs[0]).str(), doc, digest, platform, {}, blobs)) return DockerfileError{0, *e};
        return std::vector<std::string>{outputs[0]};
    }
    if (job.extract) {
        // The layers applied in order, with whiteouts; symbolic links stay
        // links, an absolute target rewritten as relative, which the local
        // cache checks against CACHE-004's target rule when it stores the
        // artifact; empty directories stay (CACHE-005).
        const std::string dir = filepath::Join(in.out, "rootfs").str();
        image.rootfs.clear();
        if (auto e = materialize(image, dir, true)) return DockerfileError{0, *e};
        for (const auto& f : listing(dir, true)) written.push_back("rootfs/" + f);
    } else {
        if (auto e = WriteArchive(filepath::Join(in.out, outputs[0]).str(), doc, digest, platform, job.tags, blobs, job.compression)) return DockerfileError{0, *e};
        written.push_back(outputs[0]);
    }
    (void)gos::WriteFile(filepath::Join(in.out, outputs[1]), digest + "\n", 0666);
    written.push_back(outputs[1]);
    return written;
}

std::string PlatformLabel(const std::string& platform) {
    std::string out = platform;
    std::replace(out.begin(), out.end(), '/', '-');
    return out;
}

std::variant<std::vector<std::string>, DockerfileError> BuildIndex(const BuildJob& job, const std::map<std::string, std::string>& archives,
                                                                   const std::string& tmp, const std::string& out,
                                                                   const std::vector<std::string>& outputs) {
    if (outputs.size() != 2) return DockerfileError{0, "the job's outputs aren't those of an index"};
    std::vector<IndexEntry> entries;
    std::vector<ArchiveBlob> blobs;
    std::size_t k = 0;
    for (const auto& [platform, v] : job.index) {
        auto it = archives.find(platform);
        if (it == archives.end()) return DockerfileError{0, std::format("the image for {} isn't there", platform)};
        auto img = UnpackImage(it->second, filepath::Join(tmp, std::format("image-{}", k++)).str());
        if (auto* e = std::get_if<std::string>(&img)) return DockerfileError{0, *e};
        const Image& im = std::get<Image>(img);
        for (const auto& b : im.parts) blobs.push_back(ArchiveBlob{b.digest, filepath::Join(im.blobs, HexPart(b.digest)).str(), std::nullopt});
        blobs.push_back(ArchiveBlob{im.digest, {}, im.manifest.bytes});
        entries.push_back(IndexEntry{platform, im.digest, static_cast<std::int64_t>(im.manifest.bytes.size()), OciManifest});
    }
    Document index = IndexOf(entries);
    if (!job.annotations.empty()) {
        // The task's annotations, on the index as on an image's manifest.
        json::Value v = index.value;
        json::Value a(json::Value::object{});
        for (const auto& [key, val] : job.annotations) a[key] = json::Value(gopp::string(val));
        v["annotations"] = a;
        index.bytes = marshal(v);
        index.value = v;
    }
    const std::string digest = DigestOf(index.bytes);
    if (auto e = WriteArchive(filepath::Join(out, outputs[0]).str(), index, digest, "", job.tags, blobs, job.compression)) return DockerfileError{0, *e};
    (void)gos::WriteFile(filepath::Join(out, outputs[1]), digest + "\n", 0666);
    return outputs;
}

std::variant<StepState, DockerfileError> PrepareStep(const BuildJob& job, const Plan& plan, const BuildInput& in) {
    if (!job.stage || !job.run) return DockerfileError{0, "the job isn't a RUN step's"};
    const Instruction& ins = plan.stages.at(*job.stage).instructions.at(*job.run);
    std::map<std::size_t, State> states;
    State s;
    if (auto e = runStages(job, plan, in, states, job.run, &s)) return *e;
    StepState st;
    for (const auto& l : s.layers) st.layers.push_back(l.file);
    const json::Value& cfg = s.config;
    std::set<std::string> set;
    if (cfg["Env"].IsArray()) {
        for (const auto& e : cfg["Env"].AsArray()) {
            if (!e.IsString()) continue;
            std::string kv = e.AsString().str();
            auto eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            st.env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
            set.insert(kv.substr(0, eq));
        }
    }
    // An ARG's value reaches the command unless ENV sets the variable.
    for (const auto& [k, v] : s.args) {
        if (!set.contains(k)) st.env.emplace_back(k, v);
    }
    st.workdir = cfg["WorkingDir"].IsString() && !cfg["WorkingDir"].AsString().str().empty() ? cfg["WorkingDir"].AsString().str() : "/";
    st.user = cfg["User"].IsString() ? cfg["User"].AsString().str() : std::string();
    st.shell = {"/bin/sh", "-c"};
    if (cfg["Shell"].IsArray() && cfg["Shell"].size() > 0) {
        st.shell.clear();
        for (const auto& x : cfg["Shell"].AsArray()) st.shell.push_back(x.IsString() ? x.AsString().str() : std::string());
    }
    auto r = ParseRun(ins.args, s.vars, ins.heredocs);
    if (auto* e = std::get_if<std::string>(&r)) return DockerfileError{ins.line, *e};
    st.step = std::get<RunStep>(std::move(r));
    // The layers of the stages and images its bind mounts read.
    for (const auto& m : st.step.mounts) {
        if (m.type != "bind" || m.from.empty() || st.mounted.contains(m.from)) continue;
        std::vector<std::string> files;
        if (auto other = stageNamed(plan.stages, *job.stage, m.from)) {
            if (!states.contains(*other)) return DockerfileError{ins.line, std::format("RUN --mount from={}: the stage's result isn't there", m.from)};
            for (const auto& l : states.at(*other).layers) files.push_back(l.file);
        } else {
            auto base = in.bases.find(m.from);
            if (base == in.bases.end()) return DockerfileError{ins.line, std::format("RUN --mount from={}: no dependency provides the image", m.from)};
            auto b = baseState(base->second, filepath::Join(in.tmp, std::format("mount-{}", st.mounted.size())).str(),
                               plan.stages.at(*job.stage).platform);
            if (auto* e = std::get_if<std::string>(&b)) return DockerfileError{ins.line, *e};
            for (const auto& l : std::get<State>(b).layers) files.push_back(l.file);
        }
        st.mounted[m.from] = std::move(files);
    }
    return st;
}

std::vector<std::pair<std::string, std::string>> StepArgs(const BuildJob& job, const Plan& plan, std::size_t stage, std::size_t index) {
    std::vector<std::pair<std::string, std::string>> out;
    auto add = [&](const Instruction& a) {
        std::string t = trim(a.args);
        std::string name = trim(t.substr(0, t.find('=')));
        auto it = job.buildargs.find(name);
        if (it != job.buildargs.end()) out.emplace_back(name, it->second);
    };
    for (const auto& a : plan.global_args) add(a);
    const auto& ins = plan.stages.at(stage).instructions;
    for (std::size_t k = 0; k < index && k < ins.size(); ++k) {
        if (ins[k].keyword == "ARG") add(ins[k]);
    }
    return out;
}

namespace {

// The platform and environment of an image config's bytes.
std::variant<RootFs, std::string> rootFsOf(const std::string& configBytes) {
    json::Value cfg;
    if (json::Unmarshal(configBytes, &cfg) || !cfg.IsObject()) return std::string("its image config isn't JSON");
    RootFs r;
    auto str = [&](const json::Value& v) { return v.IsString() ? v.AsString().str() : std::string(); };
    r.os = str(cfg["os"]);
    r.arch = str(cfg["architecture"]);
    r.variant = str(cfg["variant"]);
    const json::Value& env = cfg["config"]["Env"];
    if (env.IsArray()) {
        for (const auto& e : env.AsArray()) {
            if (!e.IsString()) continue;
            std::string kv = e.AsString().str();
            auto eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            r.env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
    }
    return r;
}

}  // namespace

std::variant<RootFs, std::string> UnpackRootFs(const std::string& archive, const std::string& digest, const std::string& dir,
                                               const std::string& tmp, const std::string& platform) {
    auto img = UnpackImage(archive, filepath::Join(tmp, "image").str(), platform);
    if (auto* e = std::get_if<std::string>(&img)) return *e;
    const Image& im = std::get<Image>(img);
    if (im.digest != digest && (im.index.empty() || im.index != digest)) return std::format("{}: it holds the image {}, not {}", archive, im.digest, digest);
    // The config's and each layer's digest, as the manifest names them.
    for (const auto& b : im.parts) {
        const std::string file = filepath::Join(im.blobs, HexPart(b.digest)).str();
        if (std::string got = sha256File(file); got != b.digest) {
            return std::format("{}: the {} {} has the digest {}", archive, &b == &im.parts.front() ? "config" : "layer", b.digest, got);
        }
    }
    auto [configData, cerr] = gos::ReadFile(filepath::Join(im.blobs, HexPart(im.parts[0].digest)));
    if (cerr) return std::format("{}: its config can't be read", archive);
    const std::string configBytes(gopp::asStringView(configData));
    auto parsed = rootFsOf(configBytes);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: {}", archive, *e);
    RootFs r = std::get<RootFs>(std::move(parsed));
    r.digest = im.digest;
    r.rootfs = filepath::Join(dir, "rootfs").str();
    if (auto err = gos::MkdirAll(r.rootfs, 0777)) return std::format("can't create {}: {}", r.rootfs, errorText(err));
    // The image's digest, when it came from an index (DOCKER-006).
    if (!im.index.empty()) {
        if (auto err = gos::WriteFile(filepath::Join(dir, "image-digest"), im.digest, 0666)) return std::format("can't write {}: {}", dir, errorText(err));
    }
    for (std::size_t k = 1; k < im.parts.size(); ++k) {
        Layer l;
        l.digest = im.parts[k].digest;
        l.file = filepath::Join(im.blobs, HexPart(l.digest)).str();
        if (auto e = applyLayer(l, r.rootfs, true)) return std::format("{}: {}", archive, *e);
    }
    if (auto err = gos::WriteFile(filepath::Join(dir, "config.json"), configBytes, 0666)) return std::format("can't write {}: {}", dir, errorText(err));
    return r;
}

std::optional<std::string> UnpackOwned(const std::vector<std::string>& layers, const std::string& dir, int owners) {
    if (auto err = gos::MkdirAll(dir, 0755)) return std::format("can't create {}: {}", dir, errorText(err));
    // The root is root's, as an image's root directory is.
    if (owners >= 0) (void)gos::Lchown(dir, owners, owners);
    for (const auto& file : layers) {
        Layer l;
        l.file = file;
        l.digest = filepath::Base(file).str();
        if (auto e = applyLayer(l, dir, false, owners)) return *e;
    }
    return std::nullopt;
}

std::variant<RootFs, std::string> ReadRootFs(const std::string& dir, const std::string& digest) {
    auto [data, err] = gos::ReadFile(filepath::Join(dir, "config.json"));
    if (err) return std::format("{}: the unpacked image has no config.json", dir);
    auto parsed = rootFsOf(std::string(gopp::asStringView(data)));
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: {}", dir, *e);
    RootFs r = std::get<RootFs>(std::move(parsed));
    r.digest = digest;
    // One image of an index (DOCKER-006).
    if (auto [d, derr] = gos::ReadFile(filepath::Join(dir, "image-digest")); !derr) r.digest = std::string(gopp::asStringView(d));
    r.rootfs = filepath::Join(dir, "rootfs").str();
    return r;
}

}  // namespace jolt::oci
