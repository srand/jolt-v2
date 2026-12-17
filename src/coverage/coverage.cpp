#include "coverage/coverage.hpp"

#include "dsl/rules.hpp"
#include "files/paths.hpp"

#include <gopp/encoding/json.hpp>

#include <cxxabi.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <memory>
#include <map>
#include <set>
#include <tuple>

namespace jolt::coverage {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

constexpr std::string_view header = "jolt coverage 1";

// A path or name in a line of the data: '%', space, tab, CR and LF
// percent-encoded, so that a field never holds a separator.
std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '%' || c == ' ' || c == '\t' || c == '\n' || c == '\r') out += std::format("%{:02X}", static_cast<unsigned char>(c));
        else out += c;
    }
    return out;
}

std::optional<std::string> unescape(std::string_view s) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] != '%') {
            out += s[k];
            continue;
        }
        if (k + 2 >= s.size()) return std::nullopt;
        unsigned v = 0;
        auto [p, ec] = std::from_chars(s.data() + k + 1, s.data() + k + 3, v, 16);
        if (ec != std::errc() || p != s.data() + k + 3) return std::nullopt;
        out += static_cast<char>(v);
        k += 2;
    }
    return out;
}

std::vector<std::string_view> fields(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t k = 0;
    while (k <= line.size()) {
        std::size_t sp = line.find(' ', k);
        if (sp == std::string_view::npos) sp = line.size();
        out.push_back(line.substr(k, sp - k));
        k = sp + 1;
    }
    return out;
}

std::optional<std::int64_t> number(std::string_view s) {
    std::int64_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

// A C++ symbol demangled; as it is if it isn't one.
std::string demangleCxx(const std::string& name) {
    if (!name.starts_with("_Z")) return name;
    int status = 0;
    std::unique_ptr<char, void (*)(void*)> d(abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status), std::free);
    return status == 0 && d ? std::string(d.get()) : name;
}

// Rust's v0 mangling (RFC 2603) after its "_R", printed as rustc-demangle's
// alternate form does: without the crates' disambiguators.
class RustV0 {
public:
    explicit RustV0(std::string_view s) : s_(s) {}

    std::optional<std::string> Demangle() {
        // An encoding version, which only a future scheme would have.
        if (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') return std::nullopt;
        std::string out;
        if (!path(out, true)) return std::nullopt;
        // What follows, the instantiating crate and a vendor's suffix,
        // isn't shown.
        return out;
    }

private:
    std::string_view s_;
    std::size_t pos_ = 0;
    int depth_ = 0;

    bool eof() const { return pos_ >= s_.size(); }
    char peek() const { return eof() ? '\0' : s_[pos_]; }
    bool eat(char c) {
        if (peek() != c) return false;
        ++pos_;
        return true;
    }

    // <base-62-number>: "_" is 0, digits then "_" their value plus 1.
    std::optional<std::uint64_t> base62() {
        if (eat('_')) return 0;
        std::uint64_t v = 0;
        while (!eof() && peek() != '_') {
            char c = s_[pos_++];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10 : c >= 'A' && c <= 'Z' ? c - 'A' + 36 : -1;
            if (d < 0 || v > (UINT64_MAX - 61) / 62) return std::nullopt;
            v = v * 62 + static_cast<std::uint64_t>(d);
        }
        if (!eat('_')) return std::nullopt;
        return v + 1;
    }
    std::optional<std::uint64_t> decimal() {
        if (eof() || peek() < '0' || peek() > '9') return std::nullopt;
        if (eat('0')) return 0;
        std::uint64_t v = 0;
        while (!eof() && peek() >= '0' && peek() <= '9') {
            if (v > UINT64_MAX / 10 - 9) return std::nullopt;
            v = v * 10 + static_cast<std::uint64_t>(s_[pos_++] - '0');
        }
        return v;
    }
    // [<disambiguator>]: "s" <base-62-number>.
    std::optional<std::uint64_t> disambiguator() {
        if (!eat('s')) return 0;
        auto v = base62();
        if (!v) return std::nullopt;
        return *v + 1;
    }
    // <undisambiguated-identifier>: ["u"] <decimal-number> ["_"] <bytes>;
    // a punycode one ("u") as its encoded bytes.
    std::optional<std::string> ident() {
        const bool puny = eat('u');
        auto n = decimal();
        if (!n) return std::nullopt;
        eat('_');
        if (*n > s_.size() - pos_) return std::nullopt;
        std::string name(s_.substr(pos_, *n));
        pos_ += *n;
        if (puny) name = "punycode{" + name + "}";
        return name;
    }

    // A back reference: parses what is at the position it names, which
    // lies before it, with parse.
    bool backref(const std::function<bool()>& parse) {
        auto at = base62();
        if (!at || *at >= pos_) return false;
        const std::size_t saved = pos_;
        pos_ = static_cast<std::size_t>(*at);
        bool ok = parse();
        pos_ = saved;
        return ok;
    }

    struct Depth {
        int& d;
        explicit Depth(int& x) : d(++x) {}
        ~Depth() { --d; }
    };

    bool path(std::string& out, bool value) {
        Depth guard(depth_);
        if (depth_ > 200 || eof()) return false;
        char tag = s_[pos_++];
        switch (tag) {
        case 'C': {
            if (!disambiguator()) return false;
            auto name = ident();
            if (!name) return false;
            out += *name;
            return true;
        }
        case 'N': {
            if (eof()) return false;
            char ns = s_[pos_++];
            if (!path(out, value)) return false;
            auto dis = disambiguator();
            if (!dis) return false;
            auto name = ident();
            if (!name) return false;
            if (ns >= 'A' && ns <= 'Z') {
                // A special namespace: a closure ({closure#0}) or a shim.
                const std::string kind = ns == 'C' ? "closure" : ns == 'S' ? "shim" : std::string(1, ns);
                out += "::{" + kind + (name->empty() ? "" : ":" + *name) + "#" + std::to_string(*dis) + "}";
            } else if (!name->empty()) {
                out += "::" + *name;
            }
            return true;
        }
        case 'M': {
            // <T>: an inherent impl; its own path isn't shown.
            if (!disambiguator()) return false;
            std::string impl;
            if (!path(impl, false)) return false;
            out += "<";
            if (!type(out)) return false;
            out += ">";
            return true;
        }
        case 'X': {
            // <T as Trait>: a trait impl.
            if (!disambiguator()) return false;
            std::string impl;
            if (!path(impl, false)) return false;
            out += "<";
            if (!type(out)) return false;
            out += " as ";
            if (!path(out, false)) return false;
            out += ">";
            return true;
        }
        case 'Y': {
            out += "<";
            if (!type(out)) return false;
            out += " as ";
            if (!path(out, false)) return false;
            out += ">";
            return true;
        }
        case 'I': {
            if (!path(out, value)) return false;
            out += value ? "::<" : "<";
            for (bool first = true; !eat('E'); first = false) {
                if (eof()) return false;
                if (!first) out += ", ";
                if (!genericArg(out)) return false;
            }
            out += ">";
            return true;
        }
        case 'B':
            return backref([&] { return path(out, value); });
        default:
            return false;
        }
    }

    bool genericArg(std::string& out) {
        if (eat('L')) {
            if (!base62()) return false;
            out += "'_";
            return true;
        }
        if (eat('K')) return constant(out);
        return type(out);
    }

    bool constant(std::string& out) {
        Depth guard(depth_);
        if (depth_ > 200) return false;
        if (eat('p')) {
            out += "_";
            return true;
        }
        if (eat('B')) return backref([&] { return constant(out); });
        if (eof()) return false;
        const char t = s_[pos_++];
        const bool negative = eat('n');
        std::uint64_t v = 0;
        bool big = false;
        while (!eof() && peek() != '_') {
            char c = s_[pos_++];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return false;
            if (v > (UINT64_MAX >> 4)) big = true;
            v = (v << 4) | static_cast<std::uint64_t>(d);
        }
        if (!eat('_')) return false;
        if (t == 'b') out += v ? "true" : "false";
        else if (big) out += "{big}";
        else out += (negative ? "-" : "") + std::to_string(v);
        return true;
    }

    bool type(std::string& out) {
        Depth guard(depth_);
        if (depth_ > 200 || eof()) return false;
        static const std::map<char, const char*> basic = {
            {'a', "i8"},  {'b', "bool"}, {'c', "char"}, {'d', "f64"}, {'e', "str"},   {'f', "f32"}, {'h', "u8"},  {'i', "isize"}, {'j', "usize"},
            {'l', "i32"}, {'m', "u32"},  {'n', "i128"}, {'o', "u128"}, {'s', "i16"}, {'t', "u16"}, {'u', "()"},  {'v', "..."},   {'x', "i64"},
            {'y', "u64"}, {'z', "!"},    {'p', "_"},
        };
        const char tag = peek();
        if (auto it = basic.find(tag); it != basic.end()) {
            ++pos_;
            out += it->second;
            return true;
        }
        switch (tag) {
        case 'A':
            ++pos_;
            out += "[";
            if (!type(out)) return false;
            out += "; ";
            if (!constant(out)) return false;
            out += "]";
            return true;
        case 'S':
            ++pos_;
            out += "[";
            if (!type(out)) return false;
            out += "]";
            return true;
        case 'T': {
            ++pos_;
            out += "(";
            std::size_t n = 0;
            for (; !eat('E'); ++n) {
                if (eof()) return false;
                if (n) out += ", ";
                if (!type(out)) return false;
            }
            out += n == 1 ? ",)" : ")";
            return true;
        }
        case 'R':
        case 'Q':
            ++pos_;
            if (eat('L') && !base62()) return false;
            out += tag == 'R' ? "&" : "&mut ";
            return type(out);
        case 'P':
        case 'O':
            ++pos_;
            out += tag == 'P' ? "*const " : "*mut ";
            return type(out);
        case 'F': {
            ++pos_;
            if (eat('G') && !base62()) return false;
            if (eat('U')) out += "unsafe ";
            if (eat('K')) {
                std::string abi;
                if (eat('C')) {
                    abi = "C";
                } else {
                    auto a = ident();
                    if (!a) return false;
                    abi = *a;
                    std::replace(abi.begin(), abi.end(), '_', '-');
                }
                out += "extern \"" + abi + "\" ";
            }
            out += "fn(";
            for (bool first = true; !eat('E'); first = false) {
                if (eof()) return false;
                if (!first) out += ", ";
                if (!type(out)) return false;
            }
            out += ")";
            std::string ret;
            if (!type(ret)) return false;
            if (ret != "()") out += " -> " + ret;
            return true;
        }
        case 'D': {
            ++pos_;
            if (eat('G') && !base62()) return false;
            out += "dyn ";
            for (bool first = true; !eat('E'); first = false) {
                if (eof()) return false;
                if (!first) out += " + ";
                if (!path(out, false)) return false;
                // Its associated types' bindings: <Item = T>.
                bool bound = false;
                while (eat('p')) {
                    auto name = ident();
                    if (!name) return false;
                    out += bound ? ", " : "<";
                    out += *name + " = ";
                    if (!type(out)) return false;
                    bound = true;
                }
                if (bound) out += ">";
            }
            if (!eat('L') || !base62()) return false;
            return true;
        }
        case 'B':
            ++pos_;
            return backref([&] { return type(out); });
        default:
            return path(out, false);
        }
    }
};

// A legacy Rust symbol's text as __cxa_demangle prints it, without its
// hash (::h<16 hex digits>) and with Rust's escapes ($LT$, $u20$, ..)
// replaced; nothing if it isn't one.
std::optional<std::string> rustLegacy(const std::string& demangled) {
    const auto at = demangled.rfind("::h");
    if (at == std::string::npos || demangled.size() != at + 19) return std::nullopt;
    for (std::size_t k = at + 3; k < demangled.size(); ++k) {
        if (!std::isxdigit(static_cast<unsigned char>(demangled[k]))) return std::nullopt;
    }
    const std::string s = demangled.substr(0, at);
    static const std::map<std::string, std::string> escapes = {{"SP", "@"}, {"BP", "*"}, {"RF", "&"}, {"LT", "<"}, {"GT", ">"},
                                                               {"LP", "("}, {"RP", ")"}, {"C", ","}};
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] == '$') {
            auto end = s.find('$', k + 1);
            if (end != std::string::npos) {
                const std::string e = s.substr(k + 1, end - k - 1);
                if (auto it = escapes.find(e); it != escapes.end()) {
                    out += it->second;
                    k = end;
                    continue;
                }
                if (e.size() > 1 && e[0] == 'u') {
                    unsigned v = 0;
                    auto [p, ec] = std::from_chars(e.data() + 1, e.data() + e.size(), v, 16);
                    if (ec == std::errc() && p == e.data() + e.size() && v < 0x80) {
                        out += static_cast<char>(v);
                        k = end;
                        continue;
                    }
                }
            }
        }
        // ".." is "::" in a legacy symbol's identifiers.
        if (s[k] == '.' && k + 1 < s.size() && s[k + 1] == '.') {
            out += "::";
            ++k;
            continue;
        }
        out += s[k];
    }
    return out;
}

// A function's symbol demangled: C++'s or Rust's (FromLcov).
std::string demangle(const std::string& name) {
    if (name.starts_with("_R")) return DemangleRust(name);
    const std::string d = demangleCxx(name);
    if (name.starts_with("_ZN")) {
        if (auto r = rustLegacy(d)) return *r;
    }
    return d;
}

std::string html(std::string_view s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

// A path in an href: each part percent-encoded where a URL needs it.
std::string href(std::string_view s) {
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '/' || c == '.' || c == '-' || c == '_' || c == '~' ||
            c == '+') {
            out += static_cast<char>(c);
        } else {
            out += std::format("%{:02X}", c);
        }
    }
    return out;
}

}  // namespace

std::string Encode(const Data& d) {
    std::string out(header);
    out += '\n';
    for (const auto& [path, f] : d.files) {
        out += "F " + escape(path) + "\n";
        for (const auto& [line, n] : f.lines) out += std::format("L {} {}\n", line, n);
        for (const auto& [key, n] : f.functions) out += std::format("N {} {} {}\n", key.first, n, escape(key.second));
        for (const auto& [key, taken] : f.branches) out += std::format("B {} {} {}\n", key.first, key.second, taken ? 1 : 0);
    }
    return out;
}

std::variant<Data, std::string> Decode(std::string_view text) {
    Data d;
    FileData* file = nullptr;
    std::size_t k = 0, lineNo = 0;
    bool first = true;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(k, nl - k);
        k = nl + 1;
        ++lineNo;
        if (first) {
            if (line != header) return std::string("it isn't Jolt's coverage data");
            first = false;
            continue;
        }
        if (line.empty()) continue;
        auto bad = [&] { return std::format("line {} can't be read", lineNo); };
        auto f = fields(line);
        if (f[0] == "F" && f.size() == 2) {
            auto p = unescape(f[1]);
            if (!p) return bad();
            file = &d.files[*p];
            continue;
        }
        if (!file) return bad();
        if (f[0] == "L" && f.size() == 3) {
            auto l = number(f[1]), n = number(f[2]);
            if (!l || !n) return bad();
            file->lines[*l] += *n;
        } else if (f[0] == "N" && f.size() == 4) {
            auto l = number(f[1]), n = number(f[2]);
            auto name = unescape(f[3]);
            if (!l || !n || !name) return bad();
            file->functions[{*l, *name}] += *n;
        } else if (f[0] == "B" && f.size() == 4) {
            auto l = number(f[1]), i = number(f[2]), t = number(f[3]);
            if (!l || !i || !t || (*t != 0 && *t != 1)) return bad();
            bool& taken = file->branches[{*l, *i}];
            taken = taken || *t == 1;
        } else {
            return bad();
        }
    }
    if (first) return std::string("it is empty");
    return d;
}

void Merge(Data& into, const Data& from) {
    for (const auto& [path, f] : from.files) {
        FileData& to = into.files[path];
        for (const auto& [line, n] : f.lines) to.lines[line] += n;
        for (const auto& [key, n] : f.functions) to.functions[key] += n;
        for (const auto& [key, taken] : f.branches) {
            bool& t = to.branches[key];
            t = t || taken;
        }
    }
}

std::optional<std::string> WorkspacePath(const std::string& file, const std::string& cwd, const std::string& root) {
    if (file.empty()) return std::nullopt;
    std::string abs = filepath::IsAbs(file) ? file : filepath::Join(cwd, file).str();
    abs = filepath::Clean(abs).str();
    const std::string r = filepath::Clean(root).str();
    if (!abs.starts_with(r + "/")) return std::nullopt;
    return abs.substr(r.size() + 1);
}

namespace {

std::string prefixed(const std::string& prefix, const std::string& p) { return prefix.empty() ? p : prefix + "/" + p; }

}  // namespace

std::variant<Data, std::string> FromGcovJson(std::string_view json_lines, const std::string& root, const std::string& prefix) {
    Data out;
    std::size_t k = 0, doc = 0;
    while (k < json_lines.size()) {
        std::size_t nl = json_lines.find('\n', k);
        if (nl == std::string_view::npos) nl = json_lines.size();
        std::string_view line = json_lines.substr(k, nl - k);
        k = nl + 1;
        if (line.find_first_not_of(" \t\r") == std::string_view::npos) continue;
        ++doc;
        gopp::json::Value v;
        if (gopp::json::Unmarshal(line, &v) || !v.IsObject()) return std::format("gcov's JSON document {} can't be read", doc);
        const std::string cwd = v["current_working_directory"].IsString() ? std::string(v["current_working_directory"].AsString().view()) : root;
        if (!v["files"].IsArray()) return std::format("gcov's JSON document {} has no files", doc);
        // Each document is the data of one object file, merged like any
        // data: an inline function's lines, in several objects, are summed.
        Data one;
        for (const auto& f : v["files"].AsArray()) {
            if (!f["file"].IsString()) continue;
            auto rel = WorkspacePath(std::string(f["file"].AsString().view()), cwd, root);
            if (!rel) continue;
            Data part;
            FileData& fd = part.files[prefixed(prefix, *rel)];
            if (f["functions"].IsArray()) {
                for (const auto& fn : f["functions"].AsArray()) {
                    std::string name = fn["demangled_name"].IsString() ? std::string(fn["demangled_name"].AsString().view())
                                       : fn["name"].IsString()        ? demangle(std::string(fn["name"].AsString().view()))
                                                                      : std::string();
                    std::int64_t line = fn["start_line"].IsNumber() ? static_cast<std::int64_t>(fn["start_line"].AsNumber()) : 0;
                    std::int64_t n = fn["execution_count"].IsNumber() ? static_cast<std::int64_t>(fn["execution_count"].AsNumber()) : 0;
                    fd.functions[{line, name}] += n;
                }
            }
            if (f["lines"].IsArray()) {
                // A line listed again, for another instance of a template
                // or inline function, is merged as other data are.
                for (const auto& l : f["lines"].AsArray()) {
                    if (!l["line_number"].IsNumber()) continue;
                    std::int64_t line = static_cast<std::int64_t>(l["line_number"].AsNumber());
                    std::int64_t n = l["count"].IsNumber() ? static_cast<std::int64_t>(l["count"].AsNumber()) : 0;
                    Data inst;
                    FileData& id = inst.files[prefixed(prefix, *rel)];
                    id.lines[line] = n;
                    if (l["branches"].IsArray()) {
                        std::int64_t index = 0;
                        for (const auto& b : l["branches"].AsArray()) {
                            if (b["throw"].IsBool() && b["throw"].AsBool()) continue;  // exception handling's only
                            id.branches[{line, index++}] = b["count"].IsNumber() && b["count"].AsNumber() > 0;
                        }
                    }
                    Merge(part, inst);
                }
            }
            Merge(one, part);
        }
        Merge(out, one);
    }
    return out;
}

std::variant<Data, std::string> FromLcov(std::string_view lcov, const std::string& root, const std::string& prefix) {
    Data out;
    FileData* fd = nullptr;
    std::map<std::string, std::int64_t> firstLine;  // the current file's functions, by name
    std::map<std::int64_t, std::int64_t> branchIndex;  // the next index of a line's branches
    std::size_t k = 0, lineNo = 0;
    while (k < lcov.size()) {
        std::size_t nl = lcov.find('\n', k);
        if (nl == std::string_view::npos) nl = lcov.size();
        std::string_view line = lcov.substr(k, nl - k);
        k = nl + 1;
        ++lineNo;
        while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        auto colon = line.find(':');
        std::string_view tag = line.substr(0, colon), rest = colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
        auto bad = [&] { return std::format("llvm-cov's line {} can't be read", lineNo); };
        auto split = [&](std::size_t n) {
            std::vector<std::string> parts;
            std::size_t a = 0;
            while (parts.size() + 1 < n) {
                std::size_t c = rest.find(',', a);
                if (c == std::string_view::npos) break;
                parts.emplace_back(rest.substr(a, c - a));
                a = c + 1;
            }
            parts.emplace_back(rest.substr(a));
            return parts;
        };
        if (tag == "SF") {
            firstLine.clear();
            branchIndex.clear();
            auto rel = WorkspacePath(std::string(rest), root, root);
            fd = rel ? &out.files[prefixed(prefix, *rel)] : nullptr;
            continue;
        }
        if (tag == "end_of_record") {
            fd = nullptr;
            continue;
        }
        if (!fd) continue;
        if (tag == "FN") {
            auto p = split(2);
            if (p.size() != 2) return bad();
            auto l = number(p[0]);
            if (!l) return bad();
            firstLine[p[1]] = *l;
            fd->functions[{*l, demangle(p[1])}] += 0;
        } else if (tag == "FNDA") {
            auto p = split(2);
            if (p.size() != 2) return bad();
            auto n = number(p[0]);
            if (!n) return bad();
            auto it = firstLine.find(p[1]);
            if (it == firstLine.end()) continue;
            fd->functions[{it->second, demangle(p[1])}] += *n;
        } else if (tag == "DA") {
            auto p = split(3);
            if (p.size() < 2) return bad();
            auto l = number(p[0]), n = number(p[1]);
            if (!l || !n) return bad();
            fd->lines[*l] += *n;
        } else if (tag == "BRDA") {
            auto p = split(4);
            if (p.size() != 4) return bad();
            auto l = number(p[0]);
            if (!l) return bad();
            const bool taken = p[3] != "-" && p[3] != "0";
            bool& t = fd->branches[{*l, branchIndex[*l]++}];
            t = t || taken;
        }
    }
    return out;
}

std::string DemangleRust(const std::string& symbol) {
    if (symbol.starts_with("_R")) {
        if (auto d = RustV0(std::string_view(symbol).substr(2)).Demangle()) return *d;
        return symbol;
    }
    if (symbol.starts_with("_ZN")) {
        if (auto r = rustLegacy(demangleCxx(symbol))) return *r;
    }
    return symbol;
}

namespace {

// The lines of a text, without their line ends.
std::vector<std::string_view> textLines(std::string_view text) {
    std::vector<std::string_view> out;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view l = text.substr(k, nl - k);
        while (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        out.push_back(l);
        k = nl + 1;
    }
    return out;
}

// A block of a Go cover profile: file:startLine.startCol,endLine.endCol
// statements count.
struct GoBlock {
    std::string file;
    std::int64_t start_line = 0, start_col = 0, end_line = 0, end_col = 0, statements = 0, count = 0;
};

std::optional<GoBlock> goBlock(std::string_view line) {
    const auto colon = line.rfind(':');
    if (colon == std::string_view::npos) return std::nullopt;
    GoBlock b;
    b.file = std::string(line.substr(0, colon));
    std::string_view rest = line.substr(colon + 1);
    // startLine.startCol,endLine.endCol statements count
    std::vector<std::int64_t> v;
    std::size_t k = 0;
    for (char sep : {'.', ',', '.', ' ', ' '}) {
        auto at = rest.find(sep, k);
        if (at == std::string_view::npos) return std::nullopt;
        auto n = number(rest.substr(k, at - k));
        if (!n) return std::nullopt;
        v.push_back(*n);
        k = at + 1;
    }
    auto last = number(rest.substr(k));
    if (!last) return std::nullopt;
    v.push_back(*last);
    b.start_line = v[0];
    b.start_col = v[1];
    b.end_line = v[2];
    b.end_col = v[3];
    b.statements = v[4];
    b.count = v[5];
    return b;
}

}  // namespace

std::string GoProfileOfModule(std::string_view profile, const std::string& module_path, const std::set<std::string>& skip) {
    std::string out;
    bool first = true;
    for (auto line : textLines(profile)) {
        if (first) {
            first = false;
            if (line.starts_with("mode:")) {
                out += std::string(line) + "\n";
                continue;
            }
        }
        if (line.empty()) continue;
        auto colon = line.rfind(':');
        if (colon == std::string_view::npos) continue;
        std::string_view file = line.substr(0, colon);
        if (!file.starts_with(module_path + "/")) continue;  // a package outside the module
        if (skip.contains(std::string(file.substr(module_path.size() + 1)))) continue;
        out += std::string(line) + "\n";
    }
    return out;
}

std::variant<Data, std::string> FromGoCoverProfile(std::string_view profile, std::string_view funcs, const std::string& module_path, const std::string& dir) {
    // The module's files by their paths relative to the module directory;
    // none outside it.
    auto relative = [&](std::string_view file) -> std::optional<std::string> {
        if (!file.starts_with(module_path + "/")) return std::nullopt;
        return std::string(file.substr(module_path.size() + 1));
    };
    // Each block once, with the counts of its copies summed: every package's
    // test binary lists the blocks of every package -coverpkg names.
    using Key = std::tuple<std::string, std::int64_t, std::int64_t, std::int64_t, std::int64_t>;
    std::map<Key, GoBlock> blocks;
    std::size_t lineNo = 0;
    for (auto line : textLines(profile)) {
        ++lineNo;
        if (line.empty() || (lineNo == 1 && line.starts_with("mode:"))) continue;
        auto b = goBlock(line);
        if (!b) return std::format("the cover profile's line {} can't be read", lineNo);
        auto rel = relative(b->file);
        if (!rel) continue;
        b->file = *rel;
        Key key{b->file, b->start_line, b->start_col, b->end_line, b->end_col};
        auto [it, added] = blocks.emplace(key, *b);
        if (!added) it->second.count += b->count;
    }
    Data out;
    std::map<std::string, std::vector<const GoBlock*>> byFile;  // in their order
    for (const auto& [key, b] : blocks) {
        FileData& fd = out.files[prefixed(dir, b.file)];
        byFile[b.file].push_back(&b);
        if (b.statements <= 0) continue;
        // The lines it holds statements on: not its end line when it ends
        // before that line's first column.
        std::int64_t last = b.end_line > b.start_line && b.end_col <= 1 ? b.end_line - 1 : b.end_line;
        for (std::int64_t l = b.start_line; l <= last; ++l) {
            auto [at, added] = fd.lines.emplace(l, b.count);
            if (!added) at->second = std::max(at->second, b.count);
        }
    }
    // The functions go tool cover -func prints: <file>:<line>:<tab><name><tab><percent>.
    std::map<std::string, std::vector<std::pair<std::int64_t, std::string>>> functions;
    lineNo = 0;
    for (auto line : textLines(funcs)) {
        ++lineNo;
        if (line.empty() || line.starts_with("total:")) continue;
        auto tab = line.find('\t');
        if (tab == std::string_view::npos || tab < 2 || line[tab - 1] != ':') return std::format("go tool cover -func's line {} can't be read", lineNo);
        std::string_view where = line.substr(0, tab - 1);
        auto colon = where.rfind(':');
        if (colon == std::string_view::npos) return std::format("go tool cover -func's line {} can't be read", lineNo);
        auto at = number(where.substr(colon + 1));
        if (!at) return std::format("go tool cover -func's line {} can't be read", lineNo);
        std::string_view rest = line.substr(tab);
        auto b = rest.find_first_not_of('\t');
        auto e = b == std::string_view::npos ? b : rest.find('\t', b);
        if (b == std::string_view::npos) return std::format("go tool cover -func's line {} can't be read", lineNo);
        auto rel = relative(where.substr(0, colon));
        if (!rel) continue;
        functions[*rel].emplace_back(*at, std::string(rest.substr(b, e == std::string_view::npos ? e : e - b)));
    }
    for (auto& [file, fns] : functions) {
        std::sort(fns.begin(), fns.end());
        const auto& fileBlocks = byFile[file];
        FileData& fd = out.files[prefixed(dir, file)];
        for (std::size_t k = 0; k < fns.size(); ++k) {
            const std::int64_t from = fns[k].first;
            const std::int64_t to = k + 1 < fns.size() ? fns[k + 1].first : INT64_MAX;
            // Its body's first block: the first that starts at or after its
            // line and before the next function's.
            const GoBlock* entry = nullptr;
            for (const auto* blk : fileBlocks) {
                if (blk->start_line < from || blk->start_line >= to) continue;
                if (!entry || std::pair(blk->start_line, blk->start_col) < std::pair(entry->start_line, entry->start_col)) entry = blk;
            }
            fd.functions[{from, fns[k].second}] += entry ? entry->count : 0;
        }
    }
    return out;
}

Data Listed(const Data& d, const std::string& dir, const std::vector<std::string>& included, const std::vector<std::string>& exclude) {
    Data out;
    const std::string base = dir.empty() || dir == "." ? std::string() : filepath::Clean(dir).str();
    for (const auto& [path, f] : d.files) {
        if (!base.empty() && !path.starts_with(base + "/")) continue;
        bool inIncluded = false;
        for (const auto& i : included) {
            const std::string c = filepath::Clean(i).str();
            if (c.empty() || c == "." || c == base) continue;
            // Only a workspace below this one: one that includes it holds it.
            if (!base.empty() && !c.starts_with(base + "/")) continue;
            if (path.starts_with(c + "/")) inIncluded = true;
        }
        if (inIncluded) continue;
        const std::string rel = base.empty() ? path : path.substr(base.size() + 1);
        // A pattern that ends with ** matches every file below, as
        // glob("tests/**") finds them (DSL-003).
        if (std::any_of(exclude.begin(), exclude.end(),
                        [&](const std::string& p) { return dsl::GlobMatch(p, rel) || (p.ends_with("**") && dsl::GlobMatch(p + "/*", rel)); })) {
            continue;
        }
        out.files[rel] = f;
    }
    return out;
}

std::string Percent(std::int64_t covered, std::int64_t total) {
    if (total <= 0) return "–";
    const std::int64_t tenths = covered * 1000 / total;
    return std::format("{}.{}", tenths / 10, tenths % 10);
}

Totals TotalsOf(const FileData& f) {
    Totals t;
    t.lines = static_cast<std::int64_t>(f.lines.size());
    for (const auto& [l, n] : f.lines) t.lines_hit += n > 0;
    t.functions = static_cast<std::int64_t>(f.functions.size());
    for (const auto& [k, n] : f.functions) t.functions_hit += n > 0;
    t.branches = static_cast<std::int64_t>(f.branches.size());
    for (const auto& [k, taken] : f.branches) t.branches_taken += taken;
    return t;
}

namespace {

// The pages' style: section bars and summary cards, a meter per measure,
// green where covered and red where not, and percentages tinted by level
// (high from 80 %, medium from 50 %, low below). Covered source lines are
// the ones whose hit-count cell isn't empty and that aren't marked miss.
constexpr std::string_view style = R"(* { box-sizing: border-box; }
body { margin: 0; font-family: system-ui, -apple-system, "Segoe UI", Roboto, Helvetica, Arial, sans-serif; font-size: 14px; color: #333; background: #fff; }
a { color: #0b62c4; text-decoration: none; }
a:hover { text-decoration: underline; }
.bar { background: #6f6f6f; color: #fff; padding: 0.55em 1.2em; font-size: 1.35em; font-weight: 300; margin: 0; }
.bar a { color: #fff; }
.crumbs { padding: 0.8em 1.2em 0; color: #777; }
.crumbs h1 { display: inline; font-size: 1em; font-weight: 600; color: #333; margin: 0; }
main { padding: 1.2em; overflow-x: auto; }
.cards { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 22em), 1fr)); gap: 1.2em; padding: 1.2em; }
.card { border: 1px solid #ccc; background: linear-gradient(#fff, #f2f2f2); padding: 0.9em 1em 1.1em; min-width: 0; }
.card h2 { font-size: 1.5em; font-weight: 300; color: #555; margin: 0 0 0.6em; }
.card .body { display: flex; flex-wrap: wrap; align-items: center; gap: 0.6em 0.9em; }
.card > .facts { width: 100%; }
.big { font-size: 2.4em; font-weight: 700; line-height: 1; color: #444; padding-left: 0.25em; border-left: 5px solid #bbb; white-space: nowrap; }
.big.high { border-color: #0aad0a; }
.big.medium { border-color: #e6b800; }
.big.low { border-color: #c00; }
.facts { border-collapse: collapse; flex: 1 1 13em; }
.facts th { text-align: left; font-weight: 600; padding: 0.15em 0.6em 0.15em 0; border-bottom: 1px solid #ddd; white-space: nowrap; }
.facts td { text-align: right; padding: 0.15em 0; border-bottom: 1px solid #ddd; white-space: nowrap; }
.facts tr:last-child th, .facts tr:last-child td { border-bottom: none; }
table.cov { border-collapse: collapse; width: 100%; font-variant-numeric: tabular-nums; }
table.cov th, table.cov td { padding: 0.35em 0.6em; border: 1px solid #d4d4d4; text-align: right; white-space: nowrap; }
table.cov th { background: #e8e8e8; font-weight: 600; }
table.cov th.group { background: #dcdcdc; text-align: center; }
table.cov td:first-child, table.cov th:first-child { text-align: left; white-space: normal; }
table.cov tr.total td { font-weight: 700; background: #eee; }
td.pct.high { background: #e6f5d0; }
td.pct.medium { background: #fff4c2; }
td.pct.low { background: #fce1e5; }
td.meter { width: 7em; min-width: 5em; }
.meter span { display: block; height: 0.8em; background: #c00; }
.meter span span { background: #0aad0a; }
.meter span.none { background: #ddd; }
table.source { border-collapse: collapse; width: 100%; font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; font-size: 13px; }
table.source th { background: #e8e8e8; text-align: right; padding: 0.3em 0.6em; border-bottom: 1px solid #ccc; }
table.source th:last-child { text-align: left; }
table.source td { padding: 0 0.6em; white-space: pre; text-align: right; vertical-align: top; color: #333; }
table.source td:first-child { color: #999; background: #f6f6f6; border-right: 1px solid #ddd; }
table.source td.text { text-align: left; width: 100%; }
table.source tr:not(.miss) > td:nth-child(2):not(:empty) { background: #c9eec0; }
table.source tr:not(.miss):not(.partial) > td:nth-child(2):not(:empty) ~ td.text { background: #eefbea; }
table.source tr.miss td:not(:first-child) { background: #fce1e5; }
table.source tr.miss td:nth-child(2) { background: #f4b6c0; }
table.source tr.partial td:not(:first-child) { background: #fff4c2; }
table.source tr.partial td:nth-child(3) { background: #ffe680; }
table.source tr:target td { outline: 2px solid #0b62c4; }
table.functions { border-collapse: collapse; min-width: 30em; font-variant-numeric: tabular-nums; }
table.functions th, table.functions td { padding: 0.3em 0.8em; border: 1px solid #d4d4d4; text-align: right; }
table.functions th { background: #e8e8e8; }
table.functions th:first-child, table.functions td:first-child { text-align: left; font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; }
table.functions tr.miss td { background: #fce1e5; }
)";

// The level of a measure's percentage: high from 80 %, medium from 50 %,
// low below; none where there is nothing to measure.
std::string level(std::int64_t covered, std::int64_t total) {
    if (total <= 0) return "none";
    const std::int64_t tenths = covered * 1000 / total;
    return tenths >= 800 ? "high" : tenths >= 500 ? "medium" : "low";
}

// The meter of a measure: green as wide as the covered part, red for the
// rest; grey where there is nothing to measure.
std::string meter(std::int64_t covered, std::int64_t total) {
    if (total <= 0) return "<td class=\"meter\"><span class=\"none\"></span></td>";
    return std::format("<td class=\"meter\"><span><span style=\"width:{}%\"></span></span></td>", Percent(covered, total));
}

// The cells of covered, total and percentage of one measure, and its meter;
// "–" for each where there is nothing to measure and dash is set
// (branches, rule 12).
std::string cells(std::int64_t covered, std::int64_t total, bool dash) {
    if (dash && total == 0) return "<td>–</td><td>–</td><td class=\"pct none\">–</td>" + meter(0, 0);
    const std::string pct = Percent(covered, total);
    return std::format("<td>{}</td><td>{}</td><td class=\"pct {}\">{}</td>{}", covered, total, level(covered, total), total > 0 ? pct + " %" : pct,
                       meter(covered, total));
}

std::string row(const std::string& first, const Totals& t, const std::string& cls) {
    return std::format("<tr{}><td>{}</td>{}{}{}</tr>\n", cls.empty() ? "" : " class=\"" + cls + "\"", first, cells(t.lines_hit, t.lines, false),
                       cells(t.functions_hit, t.functions, false), cells(t.branches_taken, t.branches, true));
}

std::string page(const std::string& title, const std::string& body) {
    return std::format(
        "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
        "<title>{}</title>\n<style>\n{}</style>\n</head>\n<body>\n{}</body>\n</html>\n",
        html(title), style, body);
}

// A summary card of one measure: its percentage, large, and its counts.
std::string card(std::string_view title, std::string_view noun, std::int64_t covered, std::int64_t total) {
    const std::string pct = Percent(covered, total);
    return std::format(
        "<div class=\"card\"><h2>{}</h2><div class=\"body\"><div class=\"big {}\">{}</div><table class=\"facts\">"
        "<tr><th>Covered {}:</th><td>{}</td></tr><tr><th>Uncovered {}:</th><td>{}</td></tr><tr><th>Total {}:</th><td>{}</td></tr>"
        "</table></div></div>\n",
        title, level(covered, total), total > 0 ? pct + "%" : pct, noun, covered, noun, total - covered, noun, total);
}

std::string cards(const Totals& t, std::size_t files) {
    std::string out = "<div class=\"cards\">\n";
    if (files > 0) {
        out += std::format(
            "<div class=\"card\"><h2>Information</h2><table class=\"facts\"><tr><th>Files:</th><td>{}</td></tr><tr><th>Lines:</th><td>{}</td></tr>"
            "<tr><th>Functions:</th><td>{}</td></tr><tr><th>Branches:</th><td>{}</td></tr></table></div>\n",
            files, t.lines, t.functions, t.branches > 0 ? std::to_string(t.branches) : "–");
    }
    out += card("Line coverage", "lines", t.lines_hit, t.lines);
    out += card("Function coverage", "functions", t.functions_hit, t.functions);
    if (t.branches > 0) out += card("Branch coverage", "branches", t.branches_taken, t.branches);
    else out += "<div class=\"card\"><h2>Branch coverage</h2><div class=\"body\"><div class=\"big none\">–</div><p>No branches measured.</p></div></div>\n";
    return out + "</div>\n";
}

constexpr std::string_view headings =
    "<tr><th rowspan=\"2\">File</th><th class=\"group\" colspan=\"4\">Line coverage</th><th class=\"group\" colspan=\"4\">Function coverage</th>"
    "<th class=\"group\" colspan=\"4\">Branch coverage</th></tr>\n"
    "<tr><th>Covered</th><th>Total</th><th colspan=\"2\">Percentage</th><th>Covered</th><th>Total</th><th colspan=\"2\">Percentage</th>"
    "<th>Covered</th><th>Total</th><th colspan=\"2\">Percentage</th></tr>\n";

}  // namespace

std::vector<std::pair<std::string, std::string>> Report(const Data& listed, const std::function<std::optional<std::string>(const std::string&)>& source) {
    std::vector<std::pair<std::string, std::string>> out;
    Totals all;
    std::string rows;
    for (const auto& [path, f] : listed.files) {
        Totals t = TotalsOf(f);
        all.lines += t.lines;
        all.lines_hit += t.lines_hit;
        all.functions += t.functions;
        all.functions_hit += t.functions_hit;
        all.branches += t.branches;
        all.branches_taken += t.branches_taken;
        rows += row(std::format("<a href=\"files/{}.html\">{}</a>", href(path), html(path)), t, "");
    }
    std::string body = "<h1 class=\"bar\">Summary</h1>\n" + cards(all, listed.files.size()) + "<h2 class=\"bar\">Coverage</h2>\n<main>\n<table class=\"cov\">\n" +
                       std::string(headings) + row("Total", all, "total") + rows + "</table>\n</main>\n";
    out.emplace_back("index.html", page("Coverage", body));

    for (const auto& [path, f] : listed.files) {
        // From files/<path>.html back to index.html.
        std::string up = "../";
        for (char c : path) up += c == '/' ? "../" : "";
        Totals t = TotalsOf(f);
        std::string b = std::format("<div class=\"bar\"><a href=\"{}index.html\">Coverage</a></div>\n<div class=\"crumbs\"><a href=\"{}index.html\">Summary</a> / <h1>{}</h1></div>\n{}",
                                    up, up, html(path), cards(t, 0));
        // Its lines: hit count where executable, branches not all taken.
        std::map<std::int64_t, std::pair<std::int64_t, std::int64_t>> branches;  // line -> (taken, total)
        for (const auto& [key, taken] : f.branches) {
            auto& [tk, tot] = branches[key.first];
            tk += taken;
            ++tot;
        }
        auto text = source ? source(path) : std::nullopt;
        std::vector<std::string> lines;
        if (text) {
            std::size_t k = 0;
            while (k < text->size()) {
                std::size_t nl = text->find('\n', k);
                if (nl == std::string::npos) nl = text->size();
                lines.push_back(text->substr(k, nl - k));
                k = nl + 1;
            }
        }
        std::int64_t last = static_cast<std::int64_t>(lines.size());
        if (!f.lines.empty()) last = std::max(last, f.lines.rbegin()->first);
        b += "<h2 class=\"bar\">Source</h2>\n<main>\n";
        if (!text) b += "<p>The source can't be read.</p>\n";
        b += "<table class=\"source\">\n<tr><th>Line</th><th>Hits</th><th>Branches</th><th>Source</th></tr>\n";
        for (std::int64_t n = 1; n <= last; ++n) {
            auto hit = f.lines.find(n);
            auto br = branches.find(n);
            std::string cls;
            if (hit != f.lines.end() && hit->second == 0) cls = "miss";
            else if (br != branches.end() && br->second.first < br->second.second) cls = "partial";
            std::string count = hit == f.lines.end() ? "" : std::to_string(hit->second);
            std::string bt = br != branches.end() && br->second.first < br->second.second ? std::format("{}/{}", br->second.first, br->second.second) : "";
            std::string src = n - 1 < static_cast<std::int64_t>(lines.size()) ? lines[static_cast<std::size_t>(n - 1)] : std::string();
            b += std::format("<tr id=\"L{}\"{}><td>{}</td><td>{}</td><td>{}</td><td class=\"text\">{}</td></tr>\n", n,
                             cls.empty() ? "" : " class=\"" + cls + "\"", n, count, bt, html(src));
        }
        b += "</table>\n</main>\n<h2 class=\"bar\">Functions</h2>\n<main>\n<table class=\"functions\">\n<tr><th>Function</th><th>Line</th><th>Calls</th></tr>\n";
        for (const auto& [key, calls] : f.functions) {
            b += std::format("<tr{}><td>{}</td><td><a href=\"#L{}\">{}</a></td><td>{}</td></tr>\n", calls == 0 ? " class=\"miss\"" : "", html(key.second),
                             key.first, key.first, calls);
        }
        b += "</table>\n</main>\n";
        out.emplace_back("files/" + path + ".html", page(path, b));
    }
    return out;
}

}  // namespace jolt::coverage
