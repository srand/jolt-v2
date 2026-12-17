#include "python/packages.hpp"
#include "files/paths.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <limits>
#include <map>
#include <span>
#include <set>

namespace jolt::python {

namespace gos = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool nameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'; }

std::string joined(const std::vector<std::string>& v, std::string_view sep = ", ") {
    std::string out;
    for (const auto& s : v) out += (out.empty() ? "" : std::string(sep)) + s;
    return out;
}

std::string hexOf(std::span<const gopp::byte> b) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : b) {
        auto v = static_cast<unsigned char>(c);
        out += digits[v >> 4];
        out += digits[v & 15];
    }
    return out;
}

std::optional<std::string> readAll(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

// One logical line of a requirements file: its text, its continuation
// lines joined, and the line it starts on.
struct Logical {
    std::string text;
    int line = 0;
};

std::vector<Logical> logicalLines(std::string_view text) {
    std::vector<Logical> out;
    int line = 0;
    std::optional<Logical> pending;
    std::size_t k = 0;
    while (k <= text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        ++line;
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        // A comment: # at the start or after whitespace (pip's rule).
        for (std::size_t c = 0; c < l.size(); ++c) {
            if (l[c] == '#' && (c == 0 || std::isspace(static_cast<unsigned char>(l[c - 1])))) {
                l = l.substr(0, c);
                break;
            }
        }
        bool continued = !l.empty() && l.back() == '\\';
        if (continued) l.remove_suffix(1);
        if (!pending) pending = Logical{std::string(), line};
        pending->text += std::string(l) + " ";
        if (!continued) {
            out.push_back(std::move(*pending));
            pending.reset();
        }
        if (nl == std::string_view::npos) break;
        k = nl + 1;
    }
    if (pending) out.push_back(std::move(*pending));
    return out;
}

bool isHex64(std::string_view s) {
    if (s.size() != 64) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

}  // namespace

std::string Normalize(std::string_view name) {
    std::string out;
    bool sep = false;
    for (char c : name) {
        if (c == '-' || c == '_' || c == '.') {
            sep = true;
            continue;
        }
        if (sep && !out.empty()) out += '-';
        sep = false;
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::variant<std::vector<Requirement>, RequirementError> ParseRequirements(std::string_view text) {
    std::vector<Requirement> out;
    std::map<std::string, int> seen;  // normalized name -> line
    for (const auto& l : logicalLines(text)) {
        std::string_view s = trim(l.text);
        if (s.empty()) continue;
        if (s.front() == '-') {
            std::string_view opt = s.substr(0, s.find_first_of(" \t="));
            return RequirementError{l.line, std::string(s),
                                    std::format("{} is an option line; a packages file holds only requirements pinned with == and their "
                                                "--hash=sha256: hashes",
                                                opt)};
        }
        // The requirement, up to the first option after whitespace.
        std::size_t at = std::string_view::npos;
        for (std::size_t k = 1; k < s.size(); ++k) {
            if (s[k] == '-' && std::isspace(static_cast<unsigned char>(s[k - 1]))) {
                at = k;
                break;
            }
        }
        std::string_view spec = trim(s.substr(0, at));
        std::string_view opts = at == std::string_view::npos ? std::string_view() : s.substr(at);
        Requirement r;
        r.line = l.line;
        r.entry = std::string(spec);
        auto fail = [&](std::string why) { return RequirementError{l.line, r.entry, std::move(why)}; };
        // Its name, as a URL, path or editable requirement doesn't have one.
        std::size_t k = 0;
        while (k < spec.size() && nameChar(spec[k])) ++k;
        r.name = std::string(spec.substr(0, k));
        bool urlOrPath = r.name.empty() || spec.find("://") != std::string_view::npos || (k < spec.size() && (spec[k] == '/' || spec[k] == '\\' || spec[k] == ':')) ||
                         r.name.starts_with(".") || r.name.ends_with(".whl") || r.name.ends_with(".zip") || r.name.ends_with(".tar.gz");
        std::string_view rest = trim(spec.substr(k));
        if (!urlOrPath && rest.starts_with("@")) urlOrPath = true;
        if (urlOrPath) return fail("it is a URL or path requirement; a packages file holds only requirements pinned with == to a version of the index");
        r.normalized = Normalize(r.name);
        if (rest.starts_with("[")) {
            std::size_t close = rest.find(']');
            if (close == std::string_view::npos) return fail("its extras aren't closed with ]");
            std::string_view ex = rest.substr(1, close - 1);
            while (!ex.empty()) {
                std::size_t comma = ex.find(',');
                std::string_view e = trim(ex.substr(0, comma));
                if (!e.empty()) r.extras.push_back(Normalize(e));
                if (comma == std::string_view::npos) break;
                ex.remove_prefix(comma + 1);
            }
            rest = trim(rest.substr(close + 1));
        }
        std::string_view version = rest;
        if (auto semi = rest.find(';'); semi != std::string_view::npos) {
            version = trim(rest.substr(0, semi));
            r.marker = std::string(trim(rest.substr(semi + 1)));
        }
        const bool pinned = version.starts_with("==") && !version.starts_with("===") && version.find_first_of(",<>!~*") == std::string_view::npos &&
                            !trim(version.substr(2)).empty();
        if (!pinned) return fail("it isn't pinned to one version with ==, as \"" + r.name + "==1.0\"");
        r.version = std::string(trim(version.substr(2)));
        if (r.version.find_first_of(" \t") != std::string::npos) return fail("its version isn't one version");
        // Its options: one or more --hash=sha256:<hex>.
        std::vector<std::string_view> words;
        for (std::size_t w = 0; w < opts.size();) {
            while (w < opts.size() && std::isspace(static_cast<unsigned char>(opts[w]))) ++w;
            std::size_t e = w;
            while (e < opts.size() && !std::isspace(static_cast<unsigned char>(opts[e]))) ++e;
            if (e > w) words.push_back(opts.substr(w, e - w));
            w = e;
        }
        for (std::size_t w = 0; w < words.size(); ++w) {
            std::string_view word = words[w];
            std::string_view value;
            if (word == "--hash" && w + 1 < words.size()) {
                value = words[++w];
            } else if (word.starts_with("--hash=")) {
                value = word.substr(7);
            } else {
                return fail(std::format("it has the option {}; an entry has only --hash=sha256: options", word.substr(0, word.find('='))));
            }
            if (!value.starts_with("sha256:")) return fail(std::format("its hash {} isn't a sha256 hash, as --hash=sha256:<64 hexadecimal digits>", value));
            std::string_view hex = value.substr(7);
            if (!isHex64(hex)) return fail(std::format("its hash {} isn't 64 lower-case hexadecimal digits", value));
            r.hashes.emplace_back(hex);
        }
        if (r.hashes.empty()) return fail("it has no sha256 hash; add each file's as --hash=sha256:<64 hexadecimal digits>");
        if (auto [it, added] = seen.emplace(r.normalized, l.line); !added) {
            return fail(std::format("it is a second entry of {}, which line {} names already", r.name, it->second));
        }
        out.push_back(std::move(r));
    }
    return out;
}

// ---- versions (PEP 440)

namespace {

struct Version {
    long epoch = 0;
    std::vector<long> release;
    int pre_kind = 3;  // 0 a, 1 b, 2 rc, 3 none
    long pre = 0;
    long post = -1;  // -1 none
    long dev = -1;   // -1 none
    bool valid = false;
};

Version parseVersion(std::string_view s) {
    Version v;
    std::string t = lower(trim(s));
    if (t.starts_with("v")) t.erase(0, 1);
    if (auto plus = t.find('+'); plus != std::string::npos) t.resize(plus);  // the local part doesn't order here
    std::size_t k = 0;
    auto number = [&](long& out) {
        std::size_t start = k;
        long n = 0;
        while (k < t.size() && std::isdigit(static_cast<unsigned char>(t[k]))) n = n * 10 + (t[k++] - '0');
        out = n;
        return k > start;
    };
    long n = 0;
    if (!number(n)) return v;
    if (k < t.size() && t[k] == '!') {
        v.epoch = n;
        ++k;
        if (!number(n)) return v;
    }
    v.release.push_back(n);
    while (k + 1 < t.size() && t[k] == '.' && std::isdigit(static_cast<unsigned char>(t[k + 1]))) {
        ++k;
        number(n);
        v.release.push_back(n);
    }
    auto sep = [&] {
        if (k < t.size() && (t[k] == '.' || t[k] == '-' || t[k] == '_')) ++k;
    };
    auto word = [&](std::initializer_list<std::pair<const char*, int>> words) -> std::optional<int> {
        for (auto [w, id] : words) {
            std::string_view ws(w);
            if (std::string_view(t).substr(k).starts_with(ws)) {
                k += ws.size();
                return id;
            }
        }
        return std::nullopt;
    };
    std::size_t before = k;
    sep();
    if (auto p = word({{"alpha", 0}, {"beta", 1}, {"preview", 2}, {"pre", 2}, {"rc", 2}, {"a", 0}, {"b", 1}, {"c", 2}})) {
        v.pre_kind = *p;
        sep();
        number(v.pre);
    } else {
        k = before;
    }
    before = k;
    sep();
    if (word({{"post", 0}, {"rev", 0}, {"r", 0}})) {
        sep();
        v.post = 0;
        number(v.post);
    } else if (k > before && k < t.size() && t[k - 1] == '-' && std::isdigit(static_cast<unsigned char>(t[k]))) {
        number(v.post);
    } else {
        k = before;
    }
    before = k;
    sep();
    if (word({{"dev", 0}})) {
        sep();
        v.dev = 0;
        number(v.dev);
    } else {
        k = before;
    }
    v.valid = k == t.size();
    return v;
}

}  // namespace

int CompareVersions(std::string_view a, std::string_view b) {
    Version x = parseVersion(a), y = parseVersion(b);
    if (!x.valid || !y.valid) {
        std::string p(trim(a)), q(trim(b));
        return p < q ? -1 : p > q ? 1 : 0;
    }
    auto cmp = [](long p, long q) { return p < q ? -1 : p > q ? 1 : 0; };
    if (int c = cmp(x.epoch, y.epoch)) return c;
    std::size_t n = std::max(x.release.size(), y.release.size());
    for (std::size_t k = 0; k < n; ++k) {
        long p = k < x.release.size() ? x.release[k] : 0;
        long q = k < y.release.size() ? y.release[k] : 0;
        if (int c = cmp(p, q)) return c;
    }
    // A dev release of a final release comes before its pre-releases.
    auto preKey = [](const Version& v) -> std::pair<long, long> {
        if (v.pre_kind == 3 && v.post < 0 && v.dev >= 0) return {-1, 0};
        return {v.pre_kind, v.pre};
    };
    auto [pk, pn] = preKey(x);
    auto [qk, qn] = preKey(y);
    if (int c = cmp(pk, qk)) return c;
    if (int c = cmp(pn, qn)) return c;
    if (int c = cmp(x.post, y.post)) return c;
    long xd = x.dev < 0 ? std::numeric_limits<long>::max() : x.dev;
    long yd = y.dev < 0 ? std::numeric_limits<long>::max() : y.dev;
    return cmp(xd, yd);
}

// ---- markers (PEP 508)

namespace {

class MarkerParser {
public:
    MarkerParser(std::string_view s, const MarkerEnv& env, const std::vector<std::string>& extras) : s_(s), env_(env), extras_(extras) {}

    std::variant<bool, std::string> Evaluate() {
        try {
            bool v = orExpr();
            skip();
            if (k_ != s_.size()) throw std::string(std::format("unexpected \"{}\"", s_.substr(k_)));
            return v;
        } catch (const std::string& e) {
            return std::format("the marker \"{}\" can't be read: {}", s_, e);
        }
    }

private:
    std::string_view s_;
    const MarkerEnv& env_;
    const std::vector<std::string>& extras_;
    std::size_t k_ = 0;

    void skip() {
        while (k_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[k_]))) ++k_;
    }
    bool keyword(std::string_view w) {
        skip();
        if (!s_.substr(k_).starts_with(w)) return false;
        std::size_t e = k_ + w.size();
        if (e < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[e])) || s_[e] == '_')) return false;
        k_ = e;
        return true;
    }
    bool orExpr() {
        bool v = andExpr();
        while (keyword("or")) v = andExpr() || v;
        return v;
    }
    bool andExpr() {
        bool v = atom();
        while (keyword("and")) v = atom() && v;
        return v;
    }
    struct Operand {
        std::string value;
        bool variable = false;
        std::string name;
    };
    Operand operand() {
        skip();
        if (k_ < s_.size() && (s_[k_] == '"' || s_[k_] == '\'')) {
            char q = s_[k_++];
            std::size_t end = s_.find(q, k_);
            if (end == std::string_view::npos) throw std::string("a string isn't closed");
            Operand o{std::string(s_.substr(k_, end - k_)), false, {}};
            k_ = end + 1;
            return o;
        }
        std::size_t start = k_;
        while (k_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[k_])) || s_[k_] == '_' || s_[k_] == '.')) ++k_;
        if (k_ == start) throw std::string(std::format("a value is expected at \"{}\"", s_.substr(start)));
        std::string name(s_.substr(start, k_ - start));
        Operand o;
        o.variable = true;
        o.name = name;
        if (name != "extra") {
            auto it = env_.find(name);
            if (it == env_.end()) throw std::string(std::format("there is no marker variable {}", name));
            o.value = it->second;
        }
        return o;
    }
    std::string op() {
        skip();
        for (std::string_view o : {"===", "==", "!=", "<=", ">=", "~=", "<", ">"}) {
            if (s_.substr(k_).starts_with(o)) {
                k_ += o.size();
                return std::string(o);
            }
        }
        if (keyword("in")) return "in";
        std::size_t save = k_;
        if (keyword("not") && keyword("in")) return "not in";
        k_ = save;
        throw std::string(std::format("an operator is expected at \"{}\"", s_.substr(k_)));
    }
    static bool versionLike(const std::string& v) { return parseVersion(v).valid; }
    static bool compare(const std::string& l, const std::string& o, const std::string& r) {
        if (o == "in") return r.find(l) != std::string::npos;
        if (o == "not in") return r.find(l) == std::string::npos;
        if (o == "===") return l == r;
        // ==X.* and !=X.*: a prefix match of the release.
        if ((o == "==" || o == "!=") && r.ends_with(".*")) {
            std::string prefix = r.substr(0, r.size() - 2);
            bool m = l == prefix || l.starts_with(prefix + ".");
            return o == "==" ? m : !m;
        }
        if (versionLike(l) && versionLike(r)) {
            int c = CompareVersions(l, r);
            if (o == "==") return c == 0;
            if (o == "!=") return c != 0;
            if (o == "<") return c < 0;
            if (o == "<=") return c <= 0;
            if (o == ">") return c > 0;
            if (o == ">=") return c >= 0;
            if (o == "~=") {
                // >= r, and the same release but for its last part.
                if (c < 0) return false;
                std::string prefix = r.substr(0, r.rfind('.'));
                return l == prefix || l.starts_with(prefix + ".");
            }
        }
        if (o == "==") return l == r;
        if (o == "!=") return l != r;
        if (o == "<") return l < r;
        if (o == "<=") return l <= r;
        if (o == ">") return l > r;
        if (o == ">=") return l >= r;
        return false;
    }
    bool atom() {
        skip();
        if (k_ < s_.size() && s_[k_] == '(') {
            ++k_;
            bool v = orExpr();
            skip();
            if (k_ >= s_.size() || s_[k_] != ')') throw std::string("a ( isn't closed");
            ++k_;
            return v;
        }
        Operand l = operand();
        std::string o = op();
        Operand r = operand();
        // extra: compared, normalized, with each of the extras asked for.
        if (l.name == "extra" || r.name == "extra") {
            std::vector<std::string> values = extras_.empty() ? std::vector<std::string>{""} : extras_;
            for (const auto& e : values) {
                std::string a = l.name == "extra" ? e : Normalize(l.value);
                std::string b = r.name == "extra" ? e : Normalize(r.value);
                if (compare(a, o, b)) return true;
            }
            return false;
        }
        return compare(l.value, o, r.value);
    }
};

}  // namespace

std::variant<bool, std::string> EvaluateMarker(std::string_view marker, const MarkerEnv& env, const std::vector<std::string>& extras) {
    if (trim(marker).empty()) return true;
    return MarkerParser(marker, env, extras).Evaluate();
}

// ---- wheels and the index

std::optional<WheelName> ParseWheelName(std::string_view filename) {
    if (!filename.ends_with(".whl")) return std::nullopt;
    std::string_view stem = filename.substr(0, filename.size() - 4);
    std::vector<std::string> parts;
    for (std::size_t k = 0;;) {
        std::size_t dash = stem.find('-', k);
        parts.emplace_back(stem.substr(k, dash == std::string_view::npos ? std::string_view::npos : dash - k));
        if (dash == std::string_view::npos) break;
        k = dash + 1;
    }
    if (parts.size() != 5 && parts.size() != 6) return std::nullopt;
    WheelName w;
    w.name = Normalize(parts[0]);
    w.version = parts[1];
    auto split = [](const std::string& s) {
        std::vector<std::string> out;
        for (std::size_t k = 0;;) {
            std::size_t dot = s.find('.', k);
            out.push_back(s.substr(k, dot == std::string::npos ? std::string::npos : dot - k));
            if (dot == std::string::npos) break;
            k = dot + 1;
        }
        return out;
    };
    const std::size_t n = parts.size();
    for (const auto& py : split(parts[n - 3])) {
        for (const auto& abi : split(parts[n - 2])) {
            for (const auto& plat : split(parts[n - 1])) w.tags.push_back(py + "-" + abi + "-" + plat);
        }
    }
    return w;
}

namespace {

std::string unescapeHtml(std::string_view s) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] != '&') {
            out += s[k];
            continue;
        }
        std::size_t semi = s.find(';', k);
        if (semi == std::string_view::npos || semi - k > 8) {
            out += s[k];
            continue;
        }
        std::string_view ent = s.substr(k + 1, semi - k - 1);
        if (ent == "amp") out += '&';
        else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "quot") out += '"';
        else if (ent == "apos" || ent == "#39" || ent == "#x27") out += '\'';
        else {
            out += s.substr(k, semi - k + 1);
        }
        k = semi;
    }
    return out;
}

// url resolved against base, as a browser resolves a link.
std::string resolveURL(const std::string& base, const std::string& url) {
    if (url.find("://") != std::string::npos) return url;
    std::size_t scheme = base.find("://");
    if (scheme == std::string::npos) return url;
    if (url.starts_with("//")) return base.substr(0, scheme + 1) + url;
    std::size_t hostEnd = base.find('/', scheme + 3);
    std::string origin = hostEnd == std::string::npos ? base : base.substr(0, hostEnd);
    if (url.starts_with("/")) return origin + url;
    std::string dir = hostEnd == std::string::npos ? origin + "/" : base.substr(0, base.rfind('/') + 1);
    // Without the query or fragment of base.
    std::string out = dir + url;
    // ./ and ../ parts of the path.
    std::string path = out.substr(origin.size());
    std::vector<std::string> parts;
    std::size_t k = 0;
    std::string tail;
    if (auto q = path.find_first_of("?#"); q != std::string::npos) {
        tail = path.substr(q);
        path.resize(q);
    }
    while (k <= path.size()) {
        std::size_t slash = path.find('/', k);
        std::string part = path.substr(k, slash == std::string::npos ? std::string::npos : slash - k);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (part != "." && !(part.empty() && slash != std::string::npos)) {
            parts.push_back(part);
        }
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    std::string p;
    for (const auto& x : parts) p += "/" + x;
    return origin + (p.empty() ? "/" : p) + tail;
}

}  // namespace

std::vector<IndexFile> ParseSimpleIndex(std::string_view html, const std::string& page_url) {
    std::vector<IndexFile> out;
    std::string low = lower(html);
    for (std::size_t k = 0;;) {
        std::size_t a = low.find("<a", k);
        if (a == std::string::npos) break;
        if (a + 2 < low.size() && !std::isspace(static_cast<unsigned char>(low[a + 2])) && low[a + 2] != '>') {
            k = a + 2;
            continue;
        }
        std::size_t gt = low.find('>', a);
        if (gt == std::string::npos) break;
        std::size_t close = low.find("</a>", gt);
        if (close == std::string::npos) break;
        std::string_view tag = html.substr(a, gt - a);
        std::string_view ltag = std::string_view(low).substr(a, gt - a);
        IndexFile f;
        std::string href;
        for (std::size_t h = ltag.find("href"); h != std::string_view::npos; h = ltag.find("href", h + 4)) {
            std::size_t e = h + 4;
            while (e < ltag.size() && std::isspace(static_cast<unsigned char>(ltag[e]))) ++e;
            if (e >= ltag.size() || ltag[e] != '=') continue;
            ++e;
            while (e < ltag.size() && std::isspace(static_cast<unsigned char>(ltag[e]))) ++e;
            if (e >= ltag.size()) break;
            if (tag[e] == '"' || tag[e] == '\'') {
                char q = tag[e];
                std::size_t end = tag.find(q, e + 1);
                if (end == std::string_view::npos) break;
                href = unescapeHtml(tag.substr(e + 1, end - e - 1));
            } else {
                std::size_t end = e;
                while (end < tag.size() && !std::isspace(static_cast<unsigned char>(tag[end]))) ++end;
                href = unescapeHtml(tag.substr(e, end - e));
            }
            break;
        }
        k = close + 4;
        if (href.empty()) continue;
        if (auto hash = href.find('#'); hash != std::string::npos) {
            std::string frag = href.substr(hash + 1);
            href.resize(hash);
            if (frag.starts_with("sha256=")) f.sha256 = lower(frag.substr(7));
        }
        f.url = resolveURL(page_url, href);
        f.filename = std::string(trim(unescapeHtml(html.substr(gt + 1, close - gt - 1))));
        if (f.filename.empty()) {
            std::string path = href.substr(0, href.find('?'));
            f.filename = path.substr(path.rfind('/') + 1);
        }
        out.push_back(std::move(f));
    }
    return out;
}

std::vector<std::string> RequiresDist(std::string_view metadata) {
    std::vector<std::string> out;
    std::string* last = nullptr;
    std::size_t k = 0;
    while (k <= metadata.size()) {
        std::size_t nl = metadata.find('\n', k);
        std::string_view l = metadata.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        if (l.empty()) break;  // the headers end; the description follows
        if (std::isspace(static_cast<unsigned char>(l.front()))) {
            if (last) *last += " " + std::string(trim(l));
        } else {
            last = nullptr;
            std::size_t colon = l.find(':');
            if (colon != std::string_view::npos && lower(l.substr(0, colon)) == "requires-dist") {
                out.emplace_back(trim(l.substr(colon + 1)));
                last = &out.back();
            }
        }
        if (nl == std::string_view::npos) break;
        k = nl + 1;
    }
    return out;
}

std::optional<Dependency> ParseDependency(std::string_view requires_dist) {
    std::string_view s = trim(requires_dist);
    std::size_t k = 0;
    while (k < s.size() && nameChar(s[k])) ++k;
    if (k == 0) return std::nullopt;
    Dependency d;
    d.name = Normalize(s.substr(0, k));
    if (auto semi = s.find(';'); semi != std::string_view::npos) d.marker = std::string(trim(s.substr(semi + 1)));
    return d;
}

std::string IndexOf(const std::string& pip_index_url) {
    std::string v(trim(pip_index_url));
    if (v.empty()) return DefaultIndex;
    while (v.size() > 1 && v.ends_with("/")) v.pop_back();
    return v;
}

std::optional<std::string> CheckIndex(const std::string& index) {
    if (index.starts_with("https://") && index.size() > std::string_view("https://").size()) return std::nullopt;
    return std::format("PIP_INDEX_URL is \"{}\", which isn't an https:// URL; Jolt fetches packages only from an index of the simple repository API "
                       "over https, as PIP_INDEX_URL=https://pypi.org/simple",
                       index);
}

// ---- the probe

std::variant<Probe, std::string> ParseProbe(std::string_view text) {
    Probe p;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        k = nl == std::string_view::npos ? text.size() : nl + 1;
        if (l.empty()) continue;
        if (l.starts_with("tag ")) {
            p.tags.emplace_back(l.substr(4));
        } else if (l.starts_with("env ")) {
            std::string_view rest = l.substr(4);
            std::size_t sp = rest.find(' ');
            if (sp == std::string_view::npos) return std::format("the line \"{}\" isn't \"env <name> <value>\"", l);
            p.env[std::string(rest.substr(0, sp))] = std::string(rest.substr(sp + 1));
        } else {
            return std::format("the line \"{}\" isn't a tag or a marker's value", l);
        }
    }
    if (p.tags.empty()) return std::string("it names no tag");
    return p;
}

namespace {

// Python's own: the standard library only, without the site module.
constexpr std::string_view probeScript = R"py(# Jolt runs this with the interpreter of a python toolchain, in the
# python.wheels job's sandbox (PYTHON-001): it writes the tags the
# interpreter supports, most preferred first, as pip orders them, and the
# values of the environment markers.
#   jolt-python-probe.py <file>
import os
import platform
import struct
import sys
import sysconfig


def glibc():
    try:
        v = os.confstr("CS_GNU_LIBC_VERSION")
    except (AttributeError, OSError, ValueError):
        return None
    if not v or not v.startswith("glibc "):
        return None
    try:
        major, minor = v.split()[1].split(".")[:2]
        return int(major), int(minor)
    except ValueError:
        return None


def musl():
    # The dynamic loader of the interpreter, as packaging finds it.
    try:
        with open(sys.executable, "rb") as f:
            head = f.read(64)
            if head[:4] != b"\x7fELF":
                return None
            bits = 64 if head[4] == 2 else 32
            little = head[5] == 1
            e = "<" if little else ">"
            if bits == 64:
                phoff, = struct.unpack(e + "Q", head[32:40])
                phentsize, phnum = struct.unpack(e + "HH", head[54:58])
            else:
                phoff, = struct.unpack(e + "I", head[28:32])
                phentsize, phnum = struct.unpack(e + "HH", head[42:46])
            for i in range(phnum):
                f.seek(phoff + i * phentsize)
                ph = f.read(phentsize)
                ptype, = struct.unpack(e + "I", ph[:4])
                if ptype != 3:
                    continue
                if bits == 64:
                    off, = struct.unpack(e + "Q", ph[8:16])
                    size, = struct.unpack(e + "Q", ph[32:40])
                else:
                    off, = struct.unpack(e + "I", ph[4:8])
                    size, = struct.unpack(e + "I", ph[16:20])
                f.seek(off)
                interp = f.read(size).rstrip(b"\0").decode()
                if "musl" not in interp:
                    return None
                import subprocess
                out = subprocess.run([interp], stdout=subprocess.PIPE, stderr=subprocess.PIPE).stderr.decode()
                for line in out.splitlines():
                    if line.startswith("Version "):
                        major, minor = line.split()[1].split(".")[:2]
                        return int(major), int(minor)
    except (OSError, ValueError, struct.error):
        return None
    return None


def platforms():
    plat = sysconfig.get_platform().replace("-", "_").replace(".", "_").replace(" ", "_")
    if plat.startswith("linux_"):
        arch = plat[len("linux_"):]
        if arch == "x86_64" and sys.maxsize <= 2 ** 32:
            arch = "i686"
        elif arch == "aarch64" and sys.maxsize <= 2 ** 32:
            arch = "armv7l"
        out = []
        g = glibc()
        if g and g[0] == 2:
            legacy = {17: "manylinux2014", 12: "manylinux2010", 5: "manylinux1"}
            for minor in range(g[1], 4, -1):
                out.append("manylinux_2_%d_%s" % (minor, arch))
                if minor in legacy:
                    out.append("%s_%s" % (legacy[minor], arch))
        else:
            m = musl()
            if m:
                for minor in range(m[1], -1, -1):
                    out.append("musllinux_%d_%d_%s" % (m[0], minor, arch))
        out.append("linux_" + arch)
        return out
    if plat.startswith("macosx_"):
        parts = plat.split("_")
        arch = "_".join(parts[3:])
        major = int(parts[1])
        out = []
        for m in range(major, 10, -1):
            out.append("macosx_%d_0_%s" % (m, arch))
            out.append("macosx_%d_0_universal2" % m)
        if arch == "x86_64":
            for minor in range(16, 3, -1):
                out.append("macosx_10_%d_x86_64" % minor)
                out.append("macosx_10_%d_universal2" % minor)
        return out
    return [plat]


def tags():
    major, minor = sys.version_info[:2]
    impl = {"cpython": "cp", "pypy": "pp"}.get(sys.implementation.name, sys.implementation.name[:2])
    interp = "%s%d%d" % (impl, major, minor)
    plats = platforms()
    out = []
    threaded = bool(sysconfig.get_config_var("Py_GIL_DISABLED"))
    abi = sysconfig.get_config_var("SOABI") or ""
    if impl == "cp":
        own = "cp%d%d%s" % (major, minor, "t" if threaded else "")
        abis = [own] + ([] if threaded else ["abi3"]) + ["none"]
        for a in abis:
            for p in plats:
                out.append("%s-%s-%s" % (interp, a, p))
        if not threaded:
            for m in range(minor - 1, 1, -1):
                for p in plats:
                    out.append("cp%d%d-abi3-%s" % (major, m, p))
    else:
        own = abi.split("-")[0].replace(".", "_") if abi else "none"
        for a in [own, "none"]:
            for p in plats:
                out.append("%s-%s-%s" % (interp, a, p))
    versions = ["%d%d" % (major, minor), "%d" % major] + ["%d%d" % (major, m) for m in range(minor - 1, -1, -1)]
    for v in versions:
        for p in plats:
            out.append("py%s-none-%s" % (v, p))
    out.append("%s-none-any" % interp)
    for v in versions:
        out.append("py%s-none-any" % v)
    seen = set()
    return [t for t in out if not (t in seen or seen.add(t))]


def env():
    iv = sys.implementation.version
    version = "%d.%d.%d" % (iv.major, iv.minor, iv.micro)
    if iv.releaselevel != "final":
        version += iv.releaselevel[0] + str(iv.serial)
    return {
        "implementation_name": sys.implementation.name,
        "implementation_version": version,
        "os_name": os.name,
        "platform_machine": platform.machine(),
        "platform_python_implementation": platform.python_implementation(),
        "platform_release": platform.release(),
        "platform_system": platform.system(),
        "platform_version": platform.version(),
        "python_full_version": platform.python_version(),
        "python_version": ".".join(platform.python_version_tuple()[:2]),
        "sys_platform": sys.platform,
    }


with open(sys.argv[1], "w", encoding="utf-8") as f:
    for t in tags():
        f.write("tag %s\n" % t)
    for k, v in sorted(env().items()):
        f.write("env %s %s\n" % (k, str(v).replace("\n", " ")))
)py";

constexpr std::string_view venvScript = R"py(# Jolt runs this with the interpreter of a python toolchain, in the
# python.venv job's sandbox (PYTHON-001): it lays out a virtual environment
# without pip and without the system's site packages, and writes where its
# files go; Jolt then installs the wheels into it.
#   jolt-python-venv.py <venv> <file>
import os
import platform
import sys
import sysconfig

venv, layout = sys.argv[1], sys.argv[2]
exe = os.path.realpath(sys.executable)
schemes = sysconfig.get_scheme_names()
scheme = "venv" if "venv" in schemes else ("nt" if os.name == "nt" else "posix_prefix")
paths = sysconfig.get_paths(scheme=scheme, vars={"base": venv, "platbase": venv, "installed_base": venv, "installed_platbase": venv})
rel = {k: os.path.relpath(paths[k], venv).replace(os.sep, "/") for k in ("purelib", "platlib", "scripts", "include", "data")}
for k in ("purelib", "platlib", "scripts"):
    os.makedirs(os.path.join(venv, rel[k]), exist_ok=True)
with open(os.path.join(venv, "pyvenv.cfg"), "w", encoding="utf-8") as f:
    f.write("home = %s\n" % os.path.dirname(exe))
    f.write("include-system-site-packages = false\n")
    f.write("version = %s\n" % platform.python_version())
    f.write("executable = %s\n" % exe)
bindir = os.path.join(venv, rel["scripts"])
major, minor = sys.version_info[:2]
if os.name == "nt":
    import shutil
    for name in ("python.exe", "pythonw.exe"):
        src = os.path.join(os.path.dirname(exe), name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(bindir, name))
else:
    # A copy of the interpreter, as python -m venv --copies makes it: an
    # artifact's links stay inside it (CACHE-004), and the interpreter
    # finds the environment by the pyvenv.cfg beside its directory.
    import shutil
    shutil.copyfile(os.path.realpath(exe), os.path.join(bindir, "python"))
    os.chmod(os.path.join(bindir, "python"), 0o755)
    for name in ("python3", "python%d.%d" % (major, minor)):
        os.symlink("python", os.path.join(bindir, name))
with open(layout, "w", encoding="utf-8") as f:
    for k, v in sorted(rel.items()):
        f.write("%s %s\n" % (k, v))
    f.write("version %d.%d\n" % (major, minor))
)py";

}  // namespace

std::string_view ProbeScript() { return probeScript; }
std::string_view VenvScript() { return venvScript; }

// ---- fetching

namespace {

// The bytes of url, as a page Jolt reads: an error names the url.
std::variant<std::string, std::string> getPage(const std::string& url, const std::string& file, const download::Options& o) {
    download::Job j;
    j.method = "GET";
    j.url = url;
    j.redirect = "follow";
    j.headers = {{"Accept", "text/html"}};
    download::Options po = o;
    po.progress = nullptr;
    if (auto e = download::Fetch(j, file, po)) return std::variant<std::string, std::string>(std::in_place_index<1>, *e);
    auto text = readAll(file);
    (void)gos::Remove(file);
    if (!text) return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{}: can't read the page", url));
    return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(*text));
}

std::optional<std::string> sha256Of(const std::string& file) {
    auto data = readAll(file);
    if (!data) return std::nullopt;
    auto sum = gopp::sha256::Sum256(*data);
    return hexOf(sum);
}

// The METADATA of a wheel, or why it can't be read.
std::variant<std::string, std::string> metadataOf(const std::string& wheel) {
    namespace zip = gopp::zip;
    using R = std::variant<std::string, std::string>;
    auto [zr, err] = zip::OpenReader(wheel);
    if (err && err != zip::ErrInsecurePath) return R(std::in_place_index<1>, std::format("it can't be read as a zip archive: {}", err.Error().str()));
    struct Close {
        gopp::ptr<zip::ReadCloser> r;
        ~Close() {
            if (r) r->Close();
        }
    } close{zr};
    for (const auto& f : zr->File) {
        std::string name = f->Name.str();
        auto slash = name.find('/');
        if (slash == std::string::npos || name.find('/', slash + 1) != std::string::npos) continue;
        if (!name.substr(0, slash).ends_with(".dist-info") || name.substr(slash + 1) != "METADATA") continue;
        auto [rc, oerr] = f->Open();
        if (oerr) return R(std::in_place_index<1>, std::format("its {} can't be read: {}", name, oerr.Error().str()));
        auto [data, rerr] = gopp::io::ReadAll(*rc);
        rc->Close();
        if (rerr) return R(std::in_place_index<1>, std::format("its {} can't be read: {}", name, rerr.Error().str()));
        return R(std::in_place_index<0>, std::string(gopp::asStringView(data)));
    }
    return R(std::in_place_index<1>, std::string("it has no .dist-info/METADATA"));
}

// The tags it names, the first few, for an error.
std::string someTags(const std::vector<std::string>& tags) {
    // The most preferred and the least, which are the pure Python ones.
    constexpr std::size_t first = 6, last = 3;
    if (tags.size() <= first + last) return joined(tags);
    std::vector<std::string> head(tags.begin(), tags.begin() + first);
    std::vector<std::string> tail(tags.end() - last, tags.end());
    return std::format("{}, ... ({} more), {}", joined(head), tags.size() - first - last, joined(tail));
}

}  // namespace

std::optional<std::string> FetchWheels(const std::vector<Requirement>& reqs, const Probe& probe, const std::string& index, const std::string& lock,
                                       const std::string& dir, const std::string& tmp, const download::Options& o, std::vector<std::string>* fetched) {
    if (auto e = CheckIndex(index)) return e;
    std::map<std::string, std::size_t> rank;  // tag -> preference
    for (std::size_t k = 0; k < probe.tags.size(); ++k) rank.emplace(probe.tags[k], k);
    std::set<std::string> listed;
    for (const auto& r : reqs) listed.insert(r.normalized);
    (void)gos::MkdirAll(dir, 0777);
    (void)gos::MkdirAll(tmp, 0777);
    std::size_t n = 0;
    for (const auto& r : reqs) {
        const std::string what = std::format("{} {}", r.name, r.version);
        auto applies = EvaluateMarker(r.marker, probe.env);
        if (auto* e = std::get_if<std::string>(&applies)) return std::format("{}: {}:{}: {}", what, lock, r.line, *e);
        if (!std::get<bool>(applies)) continue;
        const std::string page = std::format("{}/{}/", index, r.normalized);
        if (fetched) fetched->push_back(page);
        auto text = getPage(page, filepath::Join(tmp, std::format("page-{}", n++)).str(), o);
        if (auto* e = std::get_if<1>(&text)) return std::format("{}: the index can't be read: {}", what, *e);
        auto files = ParseSimpleIndex(std::get<0>(text), page);
        auto hashed = [&](const IndexFile& f) { return f.sha256.empty() || std::find(r.hashes.begin(), r.hashes.end(), f.sha256) != r.hashes.end(); };
        // The wheels of its version, by the most preferred tag they support.
        const IndexFile* best = nullptr;
        std::size_t bestRank = 0;
        const IndexFile* mismatched = nullptr;  // a wheel it supports whose index hash isn't listed
        bool anyOfVersion = false;
        for (const auto& f : files) {
            auto w = ParseWheelName(f.filename);
            if (!w) {
                // A source distribution of the version, which isn't built.
                if (lower(f.filename).starts_with(r.normalized) || Normalize(f.filename).starts_with(r.normalized)) anyOfVersion = true;
                continue;
            }
            if (w->name != r.normalized || CompareVersions(w->version, r.version) != 0) continue;
            anyOfVersion = true;
            std::optional<std::size_t> at;
            for (const auto& t : w->tags) {
                if (auto it = rank.find(t); it != rank.end() && (!at || it->second < *at)) at = it->second;
            }
            if (!at) continue;
            if (!hashed(f)) {
                if (!mismatched) mismatched = &f;
                continue;
            }
            if (!best || *at < bestRank) {
                best = &f;
                bestRank = *at;
            }
        }
        // A source distribution whose hash the entry lists: the wheels'
        // hashes aren't listed because only it was pinned.
        const bool sdistListed = std::any_of(files.begin(), files.end(), [&](const IndexFile& f) {
            return !ParseWheelName(f.filename) && !f.sha256.empty() && std::find(r.hashes.begin(), r.hashes.end(), f.sha256) != r.hashes.end();
        });
        if (!best && mismatched && !sdistListed) {
            return std::format("{}: the index's wheel {} has the sha256 {}, but {} line {} expects {}", what, mismatched->filename, mismatched->sha256, lock,
                               r.line, joined(r.hashes, " or "));
        }
        if (!best) {
            return std::format("{}: {} of its files has a hash that {} lists and supports the interpreter, whose tags are {}; Jolt installs only wheels, "
                               "and source distributions aren't built",
                               what, anyOfVersion ? "none" : "the index lists none", lock, someTags(probe.tags));
        }
        const std::string file = filepath::Join(tmp, best->filename).str();
        download::Job j;
        j.method = "GET";
        j.url = best->url;
        j.redirect = "follow";
        j.sha256 = "";  // checked below against every hash of the entry
        if (fetched) fetched->push_back(best->url);
        if (auto e = download::Fetch(j, file, o)) return std::format("{}: {}", what, *e);
        auto sum = sha256Of(file);
        if (!sum) return std::format("{}: can't read {}", what, file);
        if (std::find(r.hashes.begin(), r.hashes.end(), *sum) == r.hashes.end()) {
            return std::format("{}: the wheel {} fetched from {} has the sha256 {}, but {} line {} expects {}", what, best->filename, best->url, *sum, lock,
                               r.line, joined(r.hashes, " or "));
        }
        // The packages it requires, for the interpreter's environment.
        auto meta = metadataOf(file);
        if (auto* e = std::get_if<1>(&meta)) return std::format("{}: the wheel {}: {}", what, best->filename, *e);
        for (const auto& line : RequiresDist(std::get<0>(meta))) {
            auto d = ParseDependency(line);
            if (!d) continue;
            auto holds = EvaluateMarker(d->marker, probe.env, r.extras);
            if (auto* e = std::get_if<std::string>(&holds)) return std::format("{}: its requirement \"{}\": {}", what, line, *e);
            if (!std::get<bool>(holds) || listed.contains(d->name)) continue;
            return std::format("{} requires {}, which {} doesn't list; add it, pinned with its hashes", what, d->name, lock);
        }
        const std::string to = filepath::Join(dir, best->filename).str();
        if (auto err = gos::Rename(file, to)) return std::format("{}: can't keep {}: {}", what, best->filename, err.Error().str());
    }
    return std::nullopt;
}

// ---- installing

std::variant<Layout, std::string> ParseLayout(std::string_view text) {
    Layout l;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view line = text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        k = nl == std::string_view::npos ? text.size() : nl + 1;
        std::size_t sp = line.find(' ');
        if (sp == std::string_view::npos) continue;
        std::string key(line.substr(0, sp));
        std::string value(line.substr(sp + 1));
        if (key == "purelib") l.purelib = value;
        else if (key == "platlib") l.platlib = value;
        else if (key == "scripts") l.scripts = value;
        else if (key == "include") l.include = value;
        else if (key == "data") l.data = value;
        else if (key == "version") l.version = value;
    }
    if (l.purelib.empty() || l.scripts.empty() || l.version.empty()) return std::string("it doesn't name the environment's site-packages, scripts and version");
    if (l.platlib.empty()) l.platlib = l.purelib;
    if (l.data.empty()) l.data = ".";
    if (l.include.empty()) l.include = "include";
    return l;
}

namespace {

bool safeRel(std::string_view p) {
    if (p.empty() || p.starts_with("/") || p.find('\\') != std::string_view::npos) return false;
    for (std::size_t k = 0;;) {
        std::size_t slash = p.find('/', k);
        std::string_view part = p.substr(k, slash == std::string_view::npos ? std::string_view::npos : slash - k);
        if (part == "..") return false;
        if (slash == std::string_view::npos) break;
        k = slash + 1;
    }
    return true;
}

std::optional<std::string> writeFile(const std::string& path, std::string_view data, bool exec) {
    (void)gos::MkdirAll(filepath::Dir(path).str(), 0777);
    if (gos::WriteFile(path, data, exec ? 0777 : 0666)) return std::format("can't write {}", path);
    return std::nullopt;
}

// The [section] entries of an entry_points.txt, name = module:attr.
std::vector<std::pair<std::string, std::string>> entryPoints(std::string_view text, std::string_view section) {
    std::vector<std::pair<std::string, std::string>> out;
    bool in = false;
    std::size_t k = 0;
    while (k <= text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = trim(text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k));
        if (l.starts_with("[")) {
            in = trim(l.substr(1, l.find(']') - 1)) == section;
        } else if (in && !l.empty() && !l.starts_with("#") && !l.starts_with(";")) {
            std::size_t eq = l.find('=');
            if (eq != std::string_view::npos) out.emplace_back(std::string(trim(l.substr(0, eq))), std::string(trim(l.substr(eq + 1))));
        }
        if (nl == std::string_view::npos) break;
        k = nl + 1;
    }
    return out;
}

}  // namespace

std::optional<std::string> InstallWheels(const std::string& wheels_dir, const std::string& venv, const Layout& layout, const std::string& prefix) {
    namespace zip = gopp::zip;
    auto [entries, derr] = gos::ReadDir(wheels_dir);
    if (derr) return std::format("can't read {}: {}", wheels_dir, derr.Error().str());
    std::vector<std::string> wheels;
    for (const auto& e : entries) {
        if (e->Name().str().ends_with(".whl")) wheels.push_back(e->Name().str());
    }
    std::sort(wheels.begin(), wheels.end());
    const std::string python = prefix + "/" + layout.scripts + "/python";
    for (const auto& name : wheels) {
        const std::string file = filepath::Join(wheels_dir, name).str();
        auto [zr, err] = zip::OpenReader(file);
        if (err && err != zip::ErrInsecurePath) return std::format("the wheel {} can't be read as a zip archive: {}", name, err.Error().str());
        struct Close {
            gopp::ptr<zip::ReadCloser> r;
            ~Close() {
                if (r) r->Close();
            }
        } close{zr};
        auto wn = ParseWheelName(name);
        // Its files, by name.
        std::vector<std::pair<std::string, std::string>> files;
        std::vector<bool> execs;
        std::string distInfo, dataDir;
        for (const auto& f : zr->File) {
            std::string n = f->Name.str();
            if (n.ends_with("/")) continue;
            if (!safeRel(n)) return std::format("the wheel {} has the entry \"{}\", which leads out of its directory", name, n);
            auto [rc, oerr] = f->Open();
            if (oerr) return std::format("the wheel {}: the entry \"{}\": {}", name, n, oerr.Error().str());
            auto [data, rerr] = gopp::io::ReadAll(*rc);
            rc->Close();
            if (rerr) return std::format("the wheel {}: the entry \"{}\": {}", name, n, rerr.Error().str());
            std::string top = n.substr(0, n.find('/'));
            if (top.ends_with(".dist-info") && n.find('/') != std::string::npos) distInfo = top;
            if (top.ends_with(".data") && n.find('/') != std::string::npos) dataDir = top;
            files.emplace_back(n, std::string(gopp::asStringView(data)));
            execs.push_back(((f->ExternalAttrs >> 16) & 0111) != 0);
        }
        if (distInfo.empty()) return std::format("the wheel {} has no .dist-info directory", name);
        std::string wheelMeta;
        for (const auto& [n, d] : files) {
            if (n == distInfo + "/WHEEL") wheelMeta = d;
        }
        const bool purelib = lower(wheelMeta).find("root-is-purelib: true") != std::string::npos;
        const std::string root = purelib ? layout.purelib : layout.platlib;
        for (std::size_t k = 0; k < files.size(); ++k) {
            const auto& [n, data] = files[k];
            std::string to;
            bool exec = execs[k];
            std::string content = data;
            if (!dataDir.empty() && n.starts_with(dataDir + "/")) {
                std::string rest = n.substr(dataDir.size() + 1);
                std::string key = rest.substr(0, rest.find('/'));
                std::string below = rest.find('/') == std::string::npos ? std::string() : rest.substr(rest.find('/') + 1);
                if (below.empty()) continue;
                if (key == "purelib") to = layout.purelib + "/" + below;
                else if (key == "platlib") to = layout.platlib + "/" + below;
                else if (key == "headers") to = layout.include + "/site/python" + layout.version + "/" + (wn ? wn->name : std::string("unknown")) + "/" + below;
                else if (key == "data") to = layout.data + "/" + below;
                else if (key == "scripts") {
                    to = layout.scripts + "/" + below;
                    exec = true;
                    // #!python names the environment's interpreter.
                    if (content.starts_with("#!python")) {
                        std::size_t nl = content.find('\n');
                        content = "#!" + python + (nl == std::string::npos ? std::string("\n") : content.substr(nl));
                    }
                } else {
                    return std::format("the wheel {} has the entry \"{}\" in the unknown directory {}", name, n, key);
                }
            } else {
                to = root + "/" + n;
            }
            if (auto e = writeFile(filepath::Join(venv, to).str(), content, exec)) return std::format("the wheel {}: {}", name, *e);
        }
        if (auto e = writeFile(filepath::Join(venv, root, distInfo, "INSTALLER").str(), "jolt\n", false)) return std::format("the wheel {}: {}", name, *e);
        // Its console and GUI scripts.
        for (const auto& [n, d] : files) {
            if (n != distInfo + "/entry_points.txt") continue;
            for (const char* section : {"console_scripts", "gui_scripts"}) {
                for (const auto& [script, target] : entryPoints(d, section)) {
                    std::string spec = target.substr(0, target.find_first_of(" [")) ;
                    std::size_t colon = spec.find(':');
                    std::string module = spec.substr(0, colon);
                    std::string attr = colon == std::string::npos ? std::string() : spec.substr(colon + 1);
                    std::string head = attr.substr(0, attr.find('.'));
                    std::string text = std::format(
                        "#!{}\n# -*- coding: utf-8 -*-\nimport re\nimport sys\nfrom {} import {}\nif __name__ == \"__main__\":\n"
                        "    sys.argv[0] = re.sub(r\"(-script\\.pyw|\\.exe)?$\", \"\", sys.argv[0])\n    sys.exit({}())\n",
                        python, module, head.empty() ? module : head, attr.empty() ? module : attr);
                    if (attr.empty()) text = std::format("#!{}\nimport runpy\nrunpy.run_module(\"{}\", run_name=\"__main__\")\n", python, module);
                    if (auto e = writeFile(filepath::Join(venv, layout.scripts, script).str(), text, true)) return std::format("the wheel {}: {}", name, *e);
                }
            }
        }
    }
    return std::nullopt;
}

}  // namespace jolt::python
