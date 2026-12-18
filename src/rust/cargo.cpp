#include "rust/cargo.hpp"
#include "files/paths.hpp"

#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace jolt::rust {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

// ---- TOML

const Toml* Toml::Find(std::string_view key) const {
    if (kind != Kind::table) return nullptr;
    for (const auto& [k, v] : keys) {
        if (k == key) return &v;
    }
    return nullptr;
}

const Toml* Toml::Path(std::initializer_list<std::string_view> parts) const {
    const Toml* t = this;
    for (auto p : parts) {
        t = t ? t->Find(p) : nullptr;
    }
    return t;
}

std::optional<std::string> Toml::String() const {
    if (kind != Kind::string) return std::nullopt;
    return text;
}

namespace {

struct Fail {
    TomlError err;
};

class Parser {
public:
    explicit Parser(std::string_view s) : s_(s) {}

    Toml Parse() {
        Toml root;
        Toml* current = &root;
        for (;;) {
            skipBlank();
            if (k_ >= s_.size()) break;
            if (s_[k_] == '[') {
                bool arrayOfTables = k_ + 1 < s_.size() && s_[k_ + 1] == '[';
                k_ += arrayOfTables ? 2 : 1;
                auto keys = key();
                ws();
                if (!eat(']') || (arrayOfTables && !eat(']'))) fail("a table header isn't closed with ]");
                endOfLine();
                current = header(root, keys, arrayOfTables);
                continue;
            }
            auto keys = key();
            ws();
            if (!eat('=')) fail("a key isn't followed by =");
            ws();
            Toml v = value();
            endOfLine();
            assign(*current, keys, std::move(v));
        }
        return root;
    }

private:
    std::string_view s_;
    std::size_t k_ = 0;
    // The tables a header defined, which another header mustn't define again.
    std::set<std::string> defined_;  // their tableId

    [[noreturn]] void fail(const std::string& message) const {
        int line = 1 + static_cast<int>(std::count(s_.begin(), s_.begin() + static_cast<std::ptrdiff_t>(std::min(k_, s_.size())), '\n'));
        throw Fail{TomlError{line, message}};
    }

    bool eat(char c) {
        if (k_ < s_.size() && s_[k_] == c) {
            ++k_;
            return true;
        }
        return false;
    }
    void ws() {
        while (k_ < s_.size() && (s_[k_] == ' ' || s_[k_] == '\t')) ++k_;
    }
    void comment() {
        if (k_ < s_.size() && s_[k_] == '#') {
            while (k_ < s_.size() && s_[k_] != '\n') ++k_;
        }
    }
    // Spaces, comments and newlines.
    void skipBlank() {
        for (;;) {
            ws();
            comment();
            if (k_ < s_.size() && (s_[k_] == '\n' || s_[k_] == '\r')) {
                ++k_;
                continue;
            }
            return;
        }
    }
    void endOfLine() {
        ws();
        comment();
        if (k_ < s_.size() && s_[k_] == '\r') ++k_;
        if (k_ < s_.size() && s_[k_] != '\n') fail("a value is followed by something other than the end of the line");
    }

    // A key: bare or quoted parts joined by ".".
    std::vector<std::string> key() {
        std::vector<std::string> parts;
        for (;;) {
            ws();
            if (k_ >= s_.size()) fail("a key is missing");
            if (s_[k_] == '"' || s_[k_] == '\'') {
                parts.push_back(string());
            } else {
                std::size_t start = k_;
                while (k_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[k_])) || s_[k_] == '_' || s_[k_] == '-')) ++k_;
                if (k_ == start) fail("a key is missing");
                parts.emplace_back(s_.substr(start, k_ - start));
            }
            ws();
            if (!eat('.')) return parts;
        }
    }

    static void appendUtf8(std::string& out, unsigned long cp) {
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

    // A basic, literal or multi-line string, at its opening quote.
    std::string string() {
        const char q = s_[k_];
        const bool multi = s_.substr(k_, 3) == std::string(3, q);
        k_ += multi ? 3 : 1;
        if (multi && k_ < s_.size() && s_[k_] == '\n') ++k_;  // a newline right after the quotes is trimmed
        if (multi && s_.substr(k_, 2) == "\r\n") k_ += 2;
        std::string out;
        for (;;) {
            if (k_ >= s_.size()) fail("a string isn't closed");
            char c = s_[k_];
            if (multi && s_.substr(k_, 3) == std::string(3, q)) {
                k_ += 3;
                // Up to two more quotes belong to the string.
                for (int extra = 0; extra < 2 && k_ < s_.size() && s_[k_] == q; ++extra) {
                    out += q;
                    ++k_;
                }
                return out;
            }
            if (!multi && c == q) {
                ++k_;
                return out;
            }
            if (!multi && c == '\n') fail("a string isn't closed on its line");
            if (q == '"' && c == '\\') {
                ++k_;
                if (k_ >= s_.size()) fail("a string isn't closed");
                char e = s_[k_++];
                switch (e) {
                case 'b': out += '\b'; break;
                case 't': out += '\t'; break;
                case 'n': out += '\n'; break;
                case 'f': out += '\f'; break;
                case 'r': out += '\r'; break;
                case 'e': out += '\x1b'; break;
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case 'u':
                case 'U': {
                    std::size_t n = e == 'u' ? 4 : 8;
                    if (k_ + n > s_.size()) fail("a string has a short \\u escape");
                    unsigned long cp = 0;
                    for (std::size_t j = 0; j < n; ++j) {
                        char h = s_[k_ + j];
                        if (!std::isxdigit(static_cast<unsigned char>(h))) fail("a string has a \\u escape that isn't hexadecimal");
                        cp = cp * 16 + static_cast<unsigned long>(std::isdigit(static_cast<unsigned char>(h)) ? h - '0' : (std::tolower(h) - 'a' + 10));
                    }
                    k_ += n;
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    if (multi && (e == '\n' || e == ' ' || e == '\t' || e == '\r')) {
                        // A line-ending backslash: the whitespace up to the next text goes.
                        --k_;
                        while (k_ < s_.size() && (s_[k_] == ' ' || s_[k_] == '\t' || s_[k_] == '\n' || s_[k_] == '\r')) ++k_;
                        break;
                    }
                    fail(std::format("a string has the unknown escape \\{}", e));
                }
                continue;
            }
            out += c;
            ++k_;
        }
    }

    // Blank lines and comments inside an array.
    void skipInArray() {
        for (;;) {
            ws();
            comment();
            if (k_ < s_.size() && (s_[k_] == '\n' || s_[k_] == '\r')) {
                ++k_;
                continue;
            }
            return;
        }
    }

    Toml value() {
        if (k_ >= s_.size()) fail("a value is missing");
        char c = s_[k_];
        Toml v;
        if (c == '"' || c == '\'') {
            v.kind = Toml::Kind::string;
            v.text = string();
            return v;
        }
        if (c == '[') {
            ++k_;
            v.kind = Toml::Kind::array;
            for (;;) {
                skipInArray();
                if (eat(']')) return v;
                v.items.push_back(value());
                skipInArray();
                if (eat(',')) continue;
                if (eat(']')) return v;
                fail("an array's values aren't separated by commas");
            }
        }
        if (c == '{') {
            ++k_;
            v.kind = Toml::Kind::table;
            ws();
            if (eat('}')) return v;
            for (;;) {
                auto keys = key();
                ws();
                if (!eat('=')) fail("a key of an inline table isn't followed by =");
                ws();
                assign(v, keys, value());
                ws();
                if (eat(',')) continue;
                if (eat('}')) return v;
                fail("an inline table's values aren't separated by commas");
            }
        }
        // A boolean, a number or a date: up to a separator.
        std::size_t start = k_;
        while (k_ < s_.size() && s_[k_] != ',' && s_[k_] != ']' && s_[k_] != '}' && s_[k_] != '\n' && s_[k_] != '\r' && s_[k_] != '#') {
            // A date's time may follow a space: 1979-05-27 07:32:00.
            if (s_[k_] == ' ' || s_[k_] == '\t') {
                if (!(k_ + 1 < s_.size() && std::isdigit(static_cast<unsigned char>(s_[k_ + 1])) && s_.substr(start, k_ - start).find('-') != std::string_view::npos)) break;
            }
            ++k_;
        }
        std::string word(s_.substr(start, k_ - start));
        if (word.empty()) fail("a value is missing");
        if (word == "true" || word == "false") {
            v.kind = Toml::Kind::boolean;
            v.b = word == "true";
            return v;
        }
        v.text = word;
        bool digits = std::all_of(word.begin(), word.end(), [](char d) { return std::isdigit(static_cast<unsigned char>(d)) || d == '_' || d == '+' || d == '-'; });
        if (digits && word.find('-', 1) == std::string::npos) {
            v.kind = Toml::Kind::integer;
        } else if (word.find_first_of(":T") != std::string::npos || (word.size() >= 10 && word[4] == '-' && word[7] == '-')) {
            v.kind = Toml::Kind::datetime;
        } else {
            v.kind = Toml::Kind::floating;
        }
        return v;
    }

    // keys = v in table t, making the intermediate tables of a dotted key.
    void assign(Toml& t, const std::vector<std::string>& keys, Toml v) {
        Toml* at = &t;
        for (std::size_t j = 0; j + 1 < keys.size(); ++j) at = child(*at, keys[j], false);
        for (const auto& [k, _] : at->keys) {
            if (k == keys.back()) fail(std::format("the key \"{}\" is defined twice", k));
        }
        at->keys.emplace_back(keys.back(), std::move(v));
    }

    // The table key of t, made if missing; for an array of tables, its last
    // table.
    Toml* child(Toml& t, const std::string& key, bool header) {
        for (auto& [k, v] : t.keys) {
            if (k != key) continue;
            if (v.kind == Toml::Kind::array && !v.items.empty() && v.items.back().kind == Toml::Kind::table && header) return &v.items.back();
            if (v.kind != Toml::Kind::table) fail(std::format("the key \"{}\" is a value, not a table", key));
            return &v;
        }
        Toml n;
        n.kind = Toml::Kind::table;
        t.keys.emplace_back(key, std::move(n));
        return &t.keys.back().second;
    }

    Toml* header(Toml& root, const std::vector<std::string>& keys, bool arrayOfTables) {
        Toml* at = &root;
        for (std::size_t j = 0; j + 1 < keys.size(); ++j) at = child(*at, keys[j], true);
        const std::string& last = keys.back();
        if (arrayOfTables) {
            Toml* arr = nullptr;
            for (auto& [k, v] : at->keys) {
                if (k == last) arr = &v;
            }
            if (!arr) {
                Toml a;
                a.kind = Toml::Kind::array;
                at->keys.emplace_back(last, std::move(a));
                arr = &at->keys.back().second;
            }
            if (arr->kind != Toml::Kind::array) fail(std::format("the key \"{}\" is not an array of tables", last));
            Toml n;
            n.kind = Toml::Kind::table;
            arr->items.push_back(std::move(n));
            return &arr->items.back();
        }
        Toml* t = child(*at, last, true);
        if (!defined_.insert(tableId(root, keys)).second) fail(std::format("the table [{}] is defined twice", last));
        return t;
    }

    // A table's identity: its keys, with the index of the element of each
    // array of tables on the way, as tables move when the document grows,
    // and so pointers to them don't name them.
    static std::string tableId(const Toml& root, const std::vector<std::string>& keys) {
        std::string id;
        const Toml* at = &root;
        for (const auto& key : keys) {
            id += key;
            id += '\0';
            const Toml* next = nullptr;
            for (const auto& [k, v] : at->keys) {
                if (k == key) next = &v;
            }
            if (!next) break;
            if (next->kind == Toml::Kind::array && !next->items.empty()) {
                id += std::to_string(next->items.size() - 1);
                id += '\0';
                next = &next->items.back();
            }
            at = next;
        }
        return id;
    }
};

bool isHex64(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || (c >= 'a' && c <= 'f'); });
}

std::string joined(const std::string& dir, const std::string& file) { return dir.empty() ? file : dir + "/" + file; }

// Whether p lies below dir (a workspace path, "" for the root), or is it.
bool within(const std::string& p, const std::string& dir) { return dir.empty() || p == dir || p.starts_with(dir + "/"); }

}  // namespace

std::variant<Toml, TomlError> ParseToml(std::string_view text) {
    try {
        return Parser(text).Parse();
    } catch (const Fail& f) {
        return f.err;
    }
}

// ---- Cargo.lock

std::variant<std::vector<LockedPackage>, TomlError> ParseCargoLock(std::string_view text) {
    auto doc = ParseToml(text);
    if (auto* e = std::get_if<TomlError>(&doc)) return *e;
    const Toml& t = std::get<Toml>(doc);
    std::vector<LockedPackage> out;
    if (const Toml* ps = t.Find("package"); ps && ps->kind == Toml::Kind::array) {
        for (const auto& p : ps->items) {
            LockedPackage l;
            if (auto v = p.Find("name"); v && v->String()) l.name = *v->String();
            if (auto v = p.Find("version"); v && v->String()) l.version = *v->String();
            if (auto v = p.Find("source"); v && v->String()) l.source = *v->String();
            if (auto v = p.Find("checksum"); v && v->String()) l.checksum = *v->String();
            out.push_back(std::move(l));
        }
    }
    // Version 1: "checksum <name> <version> (<source>)" = "<sha256>" in [metadata].
    if (const Toml* m = t.Find("metadata"); m && m->kind == Toml::Kind::table) {
        for (const auto& [k, v] : m->keys) {
            if (!k.starts_with("checksum ") || !v.String()) continue;
            std::string_view rest = std::string_view(k).substr(9);
            auto sp = rest.find(' ');
            if (sp == std::string_view::npos) continue;
            std::string name(rest.substr(0, sp));
            std::string_view after = rest.substr(sp + 1);
            std::string version(after.substr(0, after.find(' ')));
            for (auto& l : out) {
                if (l.name == name && l.version == version && l.checksum.empty()) l.checksum = *v.String();
            }
        }
    }
    return out;
}

bool IsCratesIo(const std::string& source) {
    return source == "registry+https://github.com/rust-lang/crates.io-index" || source == "sparse+https://index.crates.io/" ||
           source == "sparse+https://index.crates.io";
}

std::variant<std::vector<Crate>, std::string> Plan(const std::vector<LockedPackage>& packages, const std::string& lock) {
    std::vector<Crate> out;
    for (const auto& p : packages) {
        if (p.source.empty()) continue;  // the workspace's packages and its path dependencies
        const std::string what = std::format("{}: the package {} {}", lock, p.name, p.version);
        if (p.source.starts_with("git+")) {
            return std::format("{} comes from the git repository {}: git dependencies aren't supported; Jolt fetches crates from crates.io only", what,
                               p.source.substr(4));
        }
        // An alternative registry of the sparse protocol over https, whose
        // crates are fetched with the credential of its host (DOWNLOAD-003
        // rule 4).
        const bool sparse = !IsCratesIo(p.source) && p.source.starts_with("sparse+https://");
        if (!IsCratesIo(p.source) && !sparse) {
            return std::format("{} comes from {}, which isn't crates.io or an alternative registry of the sparse protocol over https "
                               "(sparse+https://...): Jolt fetches crates only from those",
                               what, p.source);
        }
        if (p.checksum.empty()) return std::format("{} has no checksum, which Jolt checks the crate against", what);
        if (!isHex64(p.checksum)) return std::format("{} has the checksum \"{}\", which isn't a SHA-256 in hexadecimal", what, p.checksum);
        out.push_back(Crate{p.name, p.version, p.checksum, sparse ? p.source : std::string()});
    }
    return out;
}

std::string AlternativeCrateURL(const std::string& dl, const Crate& c) {
    std::string prefix;
    if (c.name.size() <= 2) prefix = std::to_string(c.name.size());
    else if (c.name.size() == 3) prefix = "3/" + c.name.substr(0, 1);
    else prefix = c.name.substr(0, 2) + "/" + c.name.substr(2, 2);
    std::string lowerPrefix = prefix;
    for (auto& ch : lowerPrefix) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const std::vector<std::pair<std::string, std::string>> markers = {
        {"{crate}", c.name}, {"{version}", c.version}, {"{prefix}", prefix}, {"{lowerprefix}", lowerPrefix}, {"{sha256-checksum}", c.checksum}};
    bool any = false;
    for (const auto& [m, v] : markers) any = any || dl.find(m) != std::string::npos;
    if (!any) {
        std::string base = dl;
        while (base.ends_with("/")) base.pop_back();
        return std::format("{}/{}/{}/download", base, c.name, c.version);
    }
    std::string out = dl;
    for (const auto& [m, v] : markers) {
        for (std::size_t at = 0; (at = out.find(m, at)) != std::string::npos; at += v.size()) out.replace(at, m.size(), v);
    }
    return out;
}

std::string CrateURL(const Crate& c) { return std::format("{}/{}/{}-{}.crate", CratesURL, c.name, c.name, c.version); }

std::string VendorDir(const Crate& c) { return c.name + "-" + c.version; }

std::string CargoChecksumJson(const std::vector<std::pair<std::string, std::string>>& file_sums, const std::string& package) {
    auto quoted = [](const std::string& s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '"' || c == '\\') out += '\\';
            if (static_cast<unsigned char>(c) < 0x20) {
                out += std::format("\\u{:04x}", static_cast<unsigned char>(c));
                continue;
            }
            out += c;
        }
        return out + "\"";
    };
    auto sorted = file_sums;
    std::sort(sorted.begin(), sorted.end());
    std::string out = "{\"files\":{";
    for (std::size_t k = 0; k < sorted.size(); ++k) out += (k ? "," : "") + quoted(sorted[k].first) + ":" + quoted(sorted[k].second);
    return out + "},\"package\":" + quoted(package) + "}";
}

// ---- Cargo.toml

std::vector<std::string> Binaries(const Toml& m, const std::string& name, const std::string& dir, const std::vector<std::string>& below) {
    std::vector<std::string> out;
    auto add = [&](const std::string& b) {
        if (!b.empty() && std::find(out.begin(), out.end(), b) == out.end()) out.push_back(b);
    };
    std::set<std::string> paths;  // the files of [[bin]] targets
    if (const Toml* bins = m.Find("bin"); bins && bins->kind == Toml::Kind::array) {
        for (const auto& b : bins->items) {
            if (auto n = b.Find("name"); n && n->String()) add(*n->String());
            if (auto p = b.Find("path"); p && p->String()) paths.insert(filepath::Clean(*p->String()).str());
        }
    }
    bool autobins = true;
    if (const Toml* a = m.Path({"package", "autobins"}); a && a->kind == Toml::Kind::boolean) autobins = a->b;
    if (!autobins) return out;
    const std::string prefix = dir.empty() ? std::string() : dir + "/";
    for (const auto& f : below) {
        if (!f.starts_with(prefix)) continue;
        std::string rel = f.substr(prefix.size());
        if (paths.contains(rel)) continue;
        if (rel == "src/main.rs") {
            add(name);
        } else if (rel.starts_with("src/bin/") && rel.ends_with(".rs")) {
            std::string r = rel.substr(8);
            if (r.find('/') == std::string::npos) add(r.substr(0, r.size() - 3));
            else if (r.ends_with("/main.rs") && r.find('/') == r.size() - 8) add(r.substr(0, r.size() - 8));
        }
    }
    return out;
}

std::variant<Workspace, std::string> ReadWorkspace(const std::string& dir, const Files& files) {
    Workspace w;
    w.dir = dir;
    const std::string rootToml = joined(dir, "Cargo.toml");
    const std::string lock = joined(dir, "Cargo.lock");
    const std::vector<std::string> below = files.below ? files.below(dir.empty() ? std::string(".") : dir) : std::vector<std::string>{};
    const std::set<std::string> belowSet(below.begin(), below.end());
    std::map<std::string, Toml> manifests;  // by package directory
    auto manifest = [&](const std::string& pkgDir) -> std::variant<const Toml*, std::string> {
        if (auto it = manifests.find(pkgDir); it != manifests.end()) return &it->second;
        const std::string file = joined(pkgDir, "Cargo.toml");
        auto text = files.read ? files.read(file) : std::nullopt;
        if (!text) return std::format("{} doesn't exist or can't be read", file);
        auto doc = ParseToml(*text);
        if (auto* e = std::get_if<TomlError>(&doc)) return std::format("{}:{}: {}", file, e->line, e->message);
        return &manifests.emplace(pkgDir, std::move(std::get<Toml>(doc))).first->second;
    };
    if (!files.read || !files.read(rootToml)) {
        return std::format("the Cargo workspace directory \"{}\" has no Cargo.toml", dir.empty() ? "." : dir);
    }
    auto root = manifest(dir);
    if (auto* e = std::get_if<std::string>(&root)) return *e;
    const Toml& rootM = *std::get<const Toml*>(root);

    // The package directories, in order: the root package, the members,
    // then path dependencies found inside the workspace directory.
    std::vector<std::string> dirs;
    auto addDir = [&](const std::string& d) {
        if (std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
    };
    if (rootM.Find("package")) addDir(dir);
    std::vector<std::string> excluded;
    if (const Toml* ex = rootM.Path({"workspace", "exclude"}); ex && ex->kind == Toml::Kind::array) {
        for (const auto& e : ex->items) {
            if (e.String()) excluded.push_back(filepath::Clean(*e.String()).str());
        }
    }
    if (const Toml* members = rootM.Path({"workspace", "members"}); members && members->kind == Toml::Kind::array) {
        // The directories below dir that hold a Cargo.toml, relative to dir.
        std::vector<std::string> candidates;
        const std::string prefix = dir.empty() ? std::string() : dir + "/";
        for (const auto& f : below) {
            if (!f.starts_with(prefix) || !f.ends_with("/Cargo.toml")) continue;
            candidates.push_back(f.substr(prefix.size(), f.size() - prefix.size() - std::string_view("/Cargo.toml").size()));
        }
        for (const auto& m : members->items) {
            if (!m.String()) continue;
            const std::string pattern = filepath::Clean(*m.String()).str();
            if (pattern.starts_with("../") || pattern == "..") {
                return std::format("{}: the member \"{}\" is outside the workspace directory; Jolt supports members inside it only", rootToml, *m.String());
            }
            bool matched = false;
            for (const auto& c : candidates) {
                auto [ok, err] = filepath::Match(pattern, c);
                if (err) return std::format("{}: the member pattern \"{}\" is malformed", rootToml, *m.String());
                if (!ok || std::find(excluded.begin(), excluded.end(), c) != excluded.end()) continue;
                matched = true;
                addDir(joined(dir, c));
            }
            if (!matched && pattern.find_first_of("*?[") == std::string::npos) {
                return std::format("{}: the member \"{}\" has no Cargo.toml", rootToml, *m.String());
            }
        }
    }
    // The path dependencies of every package, which are members when they
    // are inside the workspace directory (as cargo has it), and
    // unsupported outside it (RUST-003 rule 5).
    auto pathDeps = [&](const Toml& m, const std::string& pkgDir, const std::string& pkgName) -> std::optional<std::string> {
        std::vector<const Toml*> tables;
        for (const char* t : {"dependencies", "dev-dependencies", "build-dependencies"}) {
            if (const Toml* d = m.Find(t)) tables.push_back(d);
        }
        if (const Toml* targets = m.Find("target"); targets && targets->kind == Toml::Kind::table) {
            for (const auto& [_, spec] : targets->keys) {
                for (const char* t : {"dependencies", "dev-dependencies", "build-dependencies"}) {
                    if (const Toml* d = spec.Find(t)) tables.push_back(d);
                }
            }
        }
        if (pkgDir == dir) {
            if (const Toml* d = m.Path({"workspace", "dependencies"})) tables.push_back(d);
        }
        for (const Toml* t : tables) {
            if (t->kind != Toml::Kind::table) continue;
            for (const auto& [depName, spec] : t->keys) {
                const Toml* p = spec.Find("path");
                if (!p || !p->String()) continue;
                std::string to = filepath::Clean(joined(pkgDir.empty() ? std::string(".") : pkgDir, *p->String())).str();
                if (to == ".") to.clear();
                if (filepath::IsAbs(to) || to == ".." || to.starts_with("../") || !within(to, dir)) {
                    return std::format("the package \"{}\" has the path dependency \"{}\" at {}, outside the workspace directory \"{}\" of {}: path "
                                       "dependencies outside it aren't supported",
                                       pkgName, depName, *p->String(), dir.empty() ? "." : dir, lock);
                }
                if (!belowSet.contains(joined(to, "Cargo.toml"))) {
                    return std::format("the package \"{}\" has the path dependency \"{}\" at {}, which has no Cargo.toml", pkgName, depName, *p->String());
                }
                addDir(to);
            }
        }
        return std::nullopt;
    };
    // A virtual workspace's [workspace.dependencies] with paths.
    if (!rootM.Find("package")) {
        if (auto e = pathDeps(rootM, dir, "(the workspace)")) return *e;
    }
    for (std::size_t k = 0; k < dirs.size(); ++k) {
        const std::string d = dirs[k];
        auto m = manifest(d);
        if (auto* e = std::get_if<std::string>(&m)) return *e;
        const Toml& mt = *std::get<const Toml*>(m);
        auto name = mt.Path({"package", "name"});
        if (!name || !name->String()) return std::format("{} has no [package] name", joined(d, "Cargo.toml"));
        if (auto e = pathDeps(mt, d, *name->String())) return *e;
        w.packages.push_back(Package{*name->String(), d, Binaries(mt, *name->String(), d, below)});
    }
    if (w.packages.empty()) return std::format("{} has neither a [package] nor [workspace] members", rootToml);
    return w;
}

std::vector<std::string> InputFiles(const Workspace& w, const std::vector<std::string>& below) {
    std::set<std::string> out;
    for (const char* f : {"Cargo.toml", "Cargo.lock"}) {
        std::string p = joined(w.dir, f);
        if (std::find(below.begin(), below.end(), p) != below.end()) out.insert(p);
    }
    const std::string target = joined(w.dir, "target");
    for (const auto& f : below) {
        if (within(f, target)) continue;
        for (const auto& p : w.packages) {
            if (within(f, p.dir)) {
                out.insert(f);
                break;
            }
        }
    }
    return std::vector<std::string>(out.begin(), out.end());
}

}  // namespace jolt::rust
