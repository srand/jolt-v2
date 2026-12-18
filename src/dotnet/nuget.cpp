#include "dotnet/nuget.hpp"
#include "files/paths.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/crypto/sha512.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace jolt::dotnet {

namespace gos = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

bool digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    for (std::size_t k = 0;;) {
        std::size_t at = s.find(sep, k);
        out.push_back(s.substr(k, at == std::string_view::npos ? std::string_view::npos : at - k));
        if (at == std::string_view::npos) break;
        k = at + 1;
    }
    return out;
}

std::optional<long long> number(std::string_view s) {
    if (!digits(s) || s.size() > 15) return std::nullopt;
    long long n = 0;
    for (char c : s) n = n * 10 + (c - '0');
    return n;
}

int compareLabel(const std::string& a, const std::string& b) {
    const bool na = digits(a), nb = digits(b);
    if (na && nb) {
        auto x = number(a), y = number(b);
        if (x && y) return *x < *y ? -1 : *x > *y ? 1 : 0;
        return a.size() != b.size() ? (a.size() < b.size() ? -1 : 1) : a.compare(b) < 0 ? -1 : a == b ? 0 : 1;
    }
    if (na != nb) return na ? -1 : 1;
    std::string la = Lower(a), lb = Lower(b);
    return la < lb ? -1 : la > lb ? 1 : 0;
}

std::string quote(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
            out += c;
        }
    }
    return out + "\"";
}

std::optional<std::string> readAll(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

// The line of a byte offset of text.
int lineAt(std::string_view text, std::size_t offset) {
    offset = std::min(offset, text.size());
    return 1 + static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(offset), '\n'));
}

}  // namespace

// ---- versions

std::optional<Version> ParseVersion(std::string_view text) {
    std::string_view s = trim(text);
    if (s.empty()) return std::nullopt;
    if (auto plus = s.find('+'); plus != std::string_view::npos) {
        std::string_view meta = s.substr(plus + 1);
        if (meta.empty()) return std::nullopt;
        for (auto part : split(meta, '.')) {
            if (part.empty() || !std::all_of(part.begin(), part.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; })) {
                return std::nullopt;
            }
        }
        s = s.substr(0, plus);
    }
    Version v;
    if (auto dash = s.find('-'); dash != std::string_view::npos) {
        std::string_view pre = s.substr(dash + 1);
        if (pre.empty()) return std::nullopt;
        for (auto part : split(pre, '.')) {
            if (part.empty() || !std::all_of(part.begin(), part.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; })) {
                return std::nullopt;
            }
            v.release.emplace_back(part);
        }
        s = s.substr(0, dash);
    }
    auto parts = split(s, '.');
    if (parts.empty() || parts.size() > 4) return std::nullopt;
    long long* to[] = {&v.major, &v.minor, &v.patch, &v.revision};
    for (std::size_t k = 0; k < parts.size(); ++k) {
        auto n = number(parts[k]);
        if (!n) return std::nullopt;
        *to[k] = *n;
    }
    return v;
}

std::string Normalize(const Version& v) {
    std::string s = std::format("{}.{}.{}", v.major, v.minor, v.patch);
    if (v.revision != 0) s += std::format(".{}", v.revision);
    for (std::size_t k = 0; k < v.release.size(); ++k) s += (k ? "." : "-") + v.release[k];
    return s;
}

int Compare(const Version& a, const Version& b) {
    for (auto [x, y] : {std::pair{a.major, b.major}, std::pair{a.minor, b.minor}, std::pair{a.patch, b.patch}, std::pair{a.revision, b.revision}}) {
        if (x != y) return x < y ? -1 : 1;
    }
    if (a.release.empty() != b.release.empty()) return a.release.empty() ? 1 : -1;
    for (std::size_t k = 0; k < std::min(a.release.size(), b.release.size()); ++k) {
        if (int c = compareLabel(a.release[k], b.release[k])) return c;
    }
    if (a.release.size() != b.release.size()) return a.release.size() < b.release.size() ? -1 : 1;
    return 0;
}

std::optional<Range> ParseRange(std::string_view text) {
    std::string_view s = trim(text);
    Range r;
    if (s.empty()) return r;  // any version
    if (s.front() != '[' && s.front() != '(') {
        auto v = ParseVersion(s);
        if (!v) return std::nullopt;
        r.min = *v;
        r.min_inclusive = true;
        return r;
    }
    if (s.size() < 2 || (s.back() != ']' && s.back() != ')')) return std::nullopt;
    const bool lowIn = s.front() == '[', highIn = s.back() == ']';
    std::string_view inner = s.substr(1, s.size() - 2);
    auto comma = inner.find(',');
    if (comma == std::string_view::npos) {
        // [1.0]: exactly that version.
        if (!lowIn || !highIn) return std::nullopt;
        auto v = ParseVersion(inner);
        if (!v) return std::nullopt;
        r.min = r.max = *v;
        r.min_inclusive = r.max_inclusive = true;
        return r;
    }
    if (inner.find(',', comma + 1) != std::string_view::npos) return std::nullopt;
    std::string_view lo = trim(inner.substr(0, comma)), hi = trim(inner.substr(comma + 1));
    if (!lo.empty()) {
        auto v = ParseVersion(lo);
        if (!v) return std::nullopt;
        r.min = *v;
        r.min_inclusive = lowIn;
    }
    if (!hi.empty()) {
        auto v = ParseVersion(hi);
        if (!v) return std::nullopt;
        r.max = *v;
        r.max_inclusive = highIn;
    }
    if (r.min && r.max) {
        int c = Compare(*r.min, *r.max);
        if (c > 0 || (c == 0 && !(r.min_inclusive && r.max_inclusive))) return std::nullopt;
    }
    return r;
}

bool Satisfies(const Range& r, const Version& v) {
    if (r.min) {
        int c = Compare(v, *r.min);
        if (c < 0 || (c == 0 && !r.min_inclusive)) return false;
    }
    if (r.max) {
        int c = Compare(v, *r.max);
        if (c > 0 || (c == 0 && !r.max_inclusive)) return false;
    }
    return true;
}

std::string FormatRange(const Range& r) {
    if (r.min && r.max && r.min_inclusive && r.max_inclusive && Compare(*r.min, *r.max) == 0) return "[" + Normalize(*r.min) + "]";
    std::string s = r.min ? std::string(r.min_inclusive ? "[" : "(") + Normalize(*r.min) : std::string("(");
    s += ", ";
    s += r.max ? Normalize(*r.max) + (r.max_inclusive ? "]" : ")") : std::string(")");
    return s;
}

// ---- frameworks

Framework ParseFramework(std::string_view text) {
    Framework f;
    f.text = std::string(text);
    f.family = "other";
    std::string t = Lower(trim(text));
    auto version = [&](std::string_view v, bool dotted) -> bool {
        if (dotted) {
            auto parts = split(v, '.');
            if (parts.empty() || parts.size() > 4) return false;
            auto a = number(parts[0]);
            auto b = parts.size() > 1 ? number(parts[1]) : std::optional<long long>(0);
            if (!a || !b) return false;
            for (std::size_t k = 2; k < parts.size(); ++k) {
                if (!number(parts[k])) return false;
            }
            f.major = static_cast<int>(*a);
            f.minor = static_cast<int>(*b);
            return true;
        }
        // net462: one digit each.
        if (!digits(v) || v.empty()) return false;
        f.major = v[0] - '0';
        f.minor = v.size() > 1 ? v[1] - '0' : 0;
        return true;
    };
    std::string_view s = t;
    if (s.starts_with(".")) s.remove_prefix(1);
    // A platform-specific framework (net6.0-windows) is compatible with none.
    if (s.find('-') != std::string_view::npos) return f;
    if (s.starts_with("netstandard")) {
        if (version(s.substr(11), true)) f.family = "netstandard";
    } else if (s.starts_with("netcoreapp")) {
        if (version(s.substr(10), true)) f.family = f.major >= 5 ? "net" : "netcoreapp";
    } else if (s.starts_with("netframework")) {
        if (version(s.substr(12), true)) f.family = "netframework";
    } else if (s.starts_with("net")) {
        std::string_view v = s.substr(3);
        if (v.find('.') != std::string_view::npos) {
            if (version(v, true)) f.family = f.major >= 5 ? "net" : "netframework";
        } else if (version(v, false)) {
            f.family = "netframework";
        }
    }
    return f;
}

bool ValidTargetFramework(std::string_view text) {
    if (!text.starts_with("net")) return false;
    auto parts = split(text.substr(3), '.');
    if (parts.size() != 2) return false;
    auto a = number(parts[0]), b = number(parts[1]);
    return a && b && *a >= 5;
}

std::optional<std::size_t> Nearest(const Framework& target, const std::vector<Framework>& candidates) {
    std::optional<std::size_t> best;
    auto rank = [&](const Framework& f) -> std::optional<int> {
        auto le = [&](int a, int b, int x, int y) { return a < x || (a == x && b <= y); };
        if (target.family != "net") return f.family == target.family && le(f.major, f.minor, target.major, target.minor) ? std::optional<int>(0) : std::nullopt;
        if (f.family == "net") return le(f.major, f.minor, target.major, target.minor) ? std::optional<int>(0) : std::nullopt;
        if (f.family == "netcoreapp") return 1;
        if (f.family == "netstandard") return le(f.major, f.minor, 2, 1) ? std::optional<int>(2) : std::nullopt;
        return std::nullopt;
    };
    for (std::size_t k = 0; k < candidates.size(); ++k) {
        auto r = rank(candidates[k]);
        if (!r) continue;
        if (!best) {
            best = k;
            continue;
        }
        const Framework& b = candidates[*best];
        int br = *rank(b);
        if (*r < br || (*r == br && (candidates[k].major > b.major || (candidates[k].major == b.major && candidates[k].minor > b.minor)))) best = k;
    }
    return best;
}

// ---- the definition's packages

std::string Lower(std::string_view id) {
    std::string out(id);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::variant<PackageSpec, std::string> ParsePackageSpec(std::string_view entry) {
    auto slash = entry.find('/');
    if (slash == std::string_view::npos || entry.find('/', slash + 1) != std::string_view::npos || slash == 0 || slash + 1 == entry.size()) {
        return std::string("a package is written <id>/<version>, as \"Newtonsoft.Json/13.0.3\"");
    }
    PackageSpec p;
    p.id = std::string(entry.substr(0, slash));
    p.version = std::string(entry.substr(slash + 1));
    for (char c : p.id) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-') {
            return std::format("\"{}\" isn't a package ID: it has letters, digits, ., _ and - only", p.id);
        }
    }
    auto v = ParseVersion(p.version);
    if (!v) {
        return std::format("\"{}\" isn't an exact version: the definition pins each package to one version, as 13.0.3, not a floating version "
                           "(13.*) or a range ([13.0,14.0))",
                           p.version);
    }
    p.parsed = *v;
    return p;
}

std::string InputHash(std::vector<std::string> packages, const std::string& target_framework) {
    std::sort(packages.begin(), packages.end());
    std::string text;
    for (const auto& p : packages) text += p + "\n";
    text += target_framework + "\n";
    auto sum = gopp::sha256::Sum256(text);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

// ---- the lock file

std::variant<Lock, LockError> ParseLock(std::string_view text) {
    gopp::json::Value v;
    if (auto err = gopp::json::Unmarshal(text, &v)) {
        int line = 0;
        if (const auto* se = gopp::errors::As<gopp::json::SyntaxError>(err)) line = lineAt(text, static_cast<std::size_t>(se->offset));
        return LockError{line == 0 ? 1 : line, {}, std::format("it isn't valid JSON: {}", err->Error().str())};
    }
    if (!v.IsObject()) return LockError{1, {}, "it isn't a JSON object"};
    const auto& version = v["version"];
    if (!version.IsNumber()) return LockError{0, "version", "it has no format version"};
    if (version.AsNumber() != 1) return LockError{0, "version", std::format("its format version is {}, not 1", version.AsNumber())};
    Lock lock;
    const auto& tfm = v["target_framework"];
    if (!tfm.IsString()) return LockError{0, "target_framework", "it has no target_framework"};
    lock.target_framework = tfm.AsString().str();
    const auto& hash = v["input_hash"];
    if (!hash.IsString()) return LockError{0, "input_hash", "it has no input_hash"};
    lock.input_hash = hash.AsString().str();
    const auto& packages = v["packages"];
    if (!packages.IsObject()) return LockError{0, "packages", "it has no packages object"};
    for (const auto& [key, e] : packages.AsObject()) {
        const std::string k = key.str();
        const std::string field = "packages." + k;
        auto slash = k.rfind('/');
        if (slash == std::string::npos || slash == 0 || slash + 1 == k.size() || !ParseVersion(k.substr(slash + 1))) {
            return LockError{0, field, "an entry is keyed <id>/<version>"};
        }
        if (!e.IsObject()) return LockError{0, field, "an entry is an object with sha512 and deps"};
        LockEntry entry;
        entry.id = k.substr(0, slash);
        entry.version = k.substr(slash + 1);
        const auto& sha = e["sha512"];
        if (!sha.IsString() || sha.AsString().empty()) return LockError{0, field + ".sha512", "the entry has no sha512"};
        entry.sha512 = sha.AsString().str();
        const auto& deps = e["deps"];
        if (!deps.IsArray()) return LockError{0, field + ".deps", "the entry has no deps list"};
        for (const auto& d : deps.AsArray()) {
            if (!d.IsString()) return LockError{0, field + ".deps", "deps lists keys of entries"};
            entry.deps.push_back(d.AsString().str());
        }
        lock.entries.emplace(k, std::move(entry));
    }
    for (const auto& [k, e] : lock.entries) {
        for (const auto& d : e.deps) {
            if (!lock.entries.contains(d)) return LockError{0, "packages." + k + ".deps", std::format("it names \"{}\", which isn't an entry of the lock", d)};
        }
    }
    return lock;
}

std::string WriteLock(const Lock& lock) {
    std::string s = "{\n";
    s += "  \"input_hash\": " + quote(lock.input_hash) + ",\n";
    s += "  \"packages\": {";
    bool first = true;
    for (const auto& [k, e] : lock.entries) {
        s += first ? "\n" : ",\n";
        first = false;
        std::vector<std::string> deps = e.deps;
        std::sort(deps.begin(), deps.end());
        s += "    " + quote(k) + ": {\n";
        if (deps.empty()) {
            s += "      \"deps\": [],\n";
        } else {
            s += "      \"deps\": [\n";
            for (std::size_t n = 0; n < deps.size(); ++n) s += "        " + quote(deps[n]) + (n + 1 < deps.size() ? ",\n" : "\n");
            s += "      ],\n";
        }
        s += "      \"sha512\": " + quote(e.sha512) + "\n";
        s += "    }";
    }
    s += first ? "},\n" : "\n  },\n";
    s += "  \"target_framework\": " + quote(lock.target_framework) + ",\n";
    s += "  \"version\": 1\n";
    s += "}\n";
    return s;
}

const LockEntry* FindPackage(const Lock& lock, std::string_view id) {
    const std::string want = Lower(id);
    for (const auto& [k, e] : lock.entries) {
        if (Lower(e.id) == want) return &e;
    }
    return nullptr;
}

std::variant<Lock, std::string> CheckLock(const std::string& toolchain, const std::string& lock_path, const std::optional<std::string>& text,
                                          const std::vector<std::string>& packages, const std::string& target_framework) {
    auto bad = [&](const std::string& why) {
        return std::format("the lock file {} of the dotnet toolchain \"{}\" {}; run jolt generate nuget.lock {}", lock_path, toolchain, why, toolchain);
    };
    if (!text) return bad("doesn't exist");
    auto parsed = ParseLock(*text);
    if (auto* e = std::get_if<LockError>(&parsed)) {
        if (e->line) return bad(std::format("isn't valid: line {}: {}", e->line, e->message));
        return bad(std::format("isn't valid: the field {}: {}", e->field, e->message));
    }
    Lock lock = std::get<Lock>(std::move(parsed));
    if (lock.input_hash != InputHash(packages, target_framework)) {
        return bad("is stale: its input_hash isn't that of the toolchain's packages and target_framework as they are now");
    }
    return lock;
}

std::vector<std::string> Closure(const Lock& lock, const std::vector<std::string>& keys) {
    std::set<std::string> seen;
    std::vector<std::string> todo = keys;
    while (!todo.empty()) {
        std::string k = std::move(todo.back());
        todo.pop_back();
        if (!seen.insert(k).second) continue;
        if (auto it = lock.entries.find(k); it != lock.entries.end()) {
            for (const auto& d : it->second.deps) todo.push_back(d);
        }
    }
    return {seen.begin(), seen.end()};
}

// ---- the feed

std::optional<std::string> PackageBaseAddress(std::string_view service_index) {
    gopp::json::Value v;
    if (gopp::json::Unmarshal(service_index, &v) || !v.IsObject()) return std::nullopt;
    const auto& resources = v["resources"];
    if (!resources.IsArray()) return std::nullopt;
    for (const auto& r : resources.AsArray()) {
        if (!r.IsObject()) continue;
        const auto& type = r["@type"];
        const auto& id = r["@id"];
        if (!type.IsString() || !id.IsString()) continue;
        if (type.AsString().str() != "PackageBaseAddress/3.0.0") continue;
        std::string base = id.AsString().str();
        if (!base.ends_with("/")) base += "/";
        return base;
    }
    return std::nullopt;
}

std::string NupkgUrl(const std::string& base, std::string_view id, std::string_view version) {
    const std::string i = Lower(id), v = Lower(version);
    return std::format("{}{}/{}/{}.{}.nupkg", base, i, v, i, v);
}

std::string NuspecUrl(const std::string& base, std::string_view id, std::string_view version) {
    const std::string i = Lower(id), v = Lower(version);
    return std::format("{}{}/{}/{}.nuspec", base, i, v, i);
}

std::string VersionsUrl(const std::string& base, std::string_view id) { return std::format("{}{}/index.json", base, Lower(id)); }

std::string Sha512Base64(std::string_view data) {
    auto sum = gopp::sha512::Sum512(data);
    return gopp::base64::StdEncoding.EncodeToString(sum).str();
}

std::variant<std::string, std::string> Get(const std::string& url, const std::string& tmp_file, const download::Options& o) {
    download::Job j;
    j.method = "GET";
    j.url = url;
    j.redirect = "follow";
    download::Options po = o;
    po.progress = nullptr;
    if (auto e = download::Fetch(j, tmp_file, po)) return std::variant<std::string, std::string>(std::in_place_index<1>, *e);
    auto text = readAll(tmp_file);
    (void)gos::Remove(tmp_file);
    if (!text) return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{}: can't read what it answered", url));
    return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(*text));
}

std::variant<std::string, std::string> BaseAddressOf(const std::string& source, const std::string& tmp_file, const download::Options& o) {
    using R = std::variant<std::string, std::string>;
    auto index = Get(source, tmp_file, o);
    if (auto* e = std::get_if<1>(&index)) return R(std::in_place_index<1>, std::format("the service index of the source {} can't be read: {}", source, *e));
    auto base = PackageBaseAddress(std::get<0>(index));
    if (!base) return R(std::in_place_index<1>, std::format("the service index of the source {} names no PackageBaseAddress/3.0.0 resource", source));
    return R(std::in_place_index<0>, *base);
}

namespace {

// Whether an entry's path stays below the package's directory.
bool localPath(std::string_view name) {
    if (name.empty() || name.front() == '/' || name.front() == '\\') return false;
    if (name.size() >= 2 && name[1] == ':') return false;  // C:...
    for (std::size_t k = 0; k <= name.size();) {
        std::size_t end = name.find_first_of("/\\", k);
        std::string_view part = name.substr(k, end == std::string_view::npos ? std::string_view::npos : end - k);
        if (part == "..") return false;
        if (end == std::string_view::npos) break;
        k = end + 1;
    }
    return true;
}

struct Opened {
    gopp::ptr<gopp::zip::ReadCloser> r;
    ~Opened() {
        if (r) r->Close();
    }
};

std::variant<gopp::ptr<gopp::zip::ReadCloser>, std::string> openNupkg(const std::string& file) {
    namespace zip = gopp::zip;
    auto [zr, err] = zip::OpenReader(file);
    if (err && err != zip::ErrInsecurePath) return std::format("it isn't a valid zip archive: {}", err.Error().str());
    if (!zr) return std::string("it isn't a valid zip archive");
    for (const auto& f : zr->File) {
        std::string n = f->Name.str();
        if (!localPath(n)) {
            zr->Close();
            return std::format("its entry \"{}\" leads out of the package's directory", n);
        }
        if (f->Mode() & gopp::fs::ModeSymlink) {
            zr->Close();
            return std::format("its entry \"{}\" is a link", n);
        }
    }
    return zr;
}

}  // namespace

std::variant<std::vector<std::string>, std::string> NupkgEntries(const std::string& file) {
    auto opened = openNupkg(file);
    if (auto* e = std::get_if<std::string>(&opened)) return *e;
    Opened held{std::get<0>(opened)};
    std::vector<std::string> out;
    for (const auto& f : held.r->File) {
        std::string n = f->Name.str();
        if (!n.ends_with("/")) out.push_back(n);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string> ExtractNupkg(const std::string& file, const std::string& dir) {
    auto opened = openNupkg(file);
    if (auto* e = std::get_if<std::string>(&opened)) return *e;
    Opened held{std::get<0>(opened)};
    if (gos::MkdirAll(dir, 0777)) return std::format("can't make {}", dir);
    for (const auto& f : held.r->File) {
        std::string n = f->Name.str();
        std::replace(n.begin(), n.end(), '\\', '/');
        const std::string to = filepath::Join(dir, n).str();
        if (n.ends_with("/")) {
            (void)gos::MkdirAll(to, 0777);
            continue;
        }
        auto [rc, oerr] = f->Open();
        if (oerr) return std::format("its entry \"{}\" can't be read: {}", n, oerr.Error().str());
        auto [data, rerr] = gopp::io::ReadAll(*rc);
        rc->Close();
        if (rerr) return std::format("its entry \"{}\" can't be read: {}", n, rerr.Error().str());
        (void)gos::MkdirAll(filepath::Dir(to).str(), 0777);
        if (gos::WriteFile(to, data, 0666)) return std::format("can't write {}", to);
    }
    return std::nullopt;
}

std::optional<std::string> FetchPackages(const Lock& lock, const std::string& source, const std::string& dir, const std::string& tmp,
                                         const download::Options& o, std::vector<std::string>* fetched) {
    (void)gos::MkdirAll(dir, 0777);
    (void)gos::MkdirAll(tmp, 0777);
    if (fetched) fetched->push_back(source);
    auto base = BaseAddressOf(source, filepath::Join(tmp, "index.json").str(), o);
    if (auto* e = std::get_if<1>(&base)) return *e;
    const std::string& b = std::get<0>(base);
    std::size_t n = 0;
    for (const auto& [key, e] : lock.entries) {
        const std::string what = std::format("{} {}", e.id, e.version);
        const std::string url = NupkgUrl(b, e.id, e.version);
        if (fetched) fetched->push_back(url);
        const std::string file = filepath::Join(tmp, std::format("{}.nupkg", n++)).str();
        download::Job j;
        j.method = "GET";
        j.url = url;
        j.redirect = "follow";
        if (auto err = download::Fetch(j, file, o)) return std::format("{}: {}", what, *err);
        auto data = readAll(file);
        if (!data) return std::format("{}: can't read {}", what, file);
        const std::string actual = Sha512Base64(*data);
        if (actual != e.sha512) {
            return std::format("{}: the .nupkg fetched from {} has the sha512 {}, but the lock pins {}", what, url, actual, e.sha512);
        }
        const std::string to = filepath::Join(dir, Lower(e.id), Lower(e.version)).str();
        if (auto err = ExtractNupkg(file, to)) return std::format("{}: the .nupkg fetched from {}: {}", what, url, *err);
        (void)gos::Remove(file);
    }
    return std::nullopt;
}

// ---- packages' contents

namespace {

std::string decodeEntities(std::string_view s) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] != '&') {
            out += s[k];
            continue;
        }
        std::size_t semi = s.find(';', k);
        if (semi == std::string_view::npos) {
            out += s[k];
            continue;
        }
        std::string_view name = s.substr(k + 1, semi - k - 1);
        if (name == "amp") out += '&';
        else if (name == "lt") out += '<';
        else if (name == "gt") out += '>';
        else if (name == "quot") out += '"';
        else if (name == "apos") out += '\'';
        else if (name.starts_with("#")) {
            unsigned long code = 0;
            std::string_view num = name.substr(1);
            int base = 10;
            if (num.starts_with("x") || num.starts_with("X")) {
                base = 16;
                num.remove_prefix(1);
            }
            for (char c : num) code = code * static_cast<unsigned long>(base) + static_cast<unsigned long>(std::isdigit(static_cast<unsigned char>(c)) ? c - '0' : std::tolower(c) - 'a' + 10);
            if (code < 0x80) out += static_cast<char>(code);
            else if (code < 0x800) {
                out += static_cast<char>(0xc0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3f));
            } else {
                out += static_cast<char>(0xe0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
                out += static_cast<char>(0x80 | (code & 0x3f));
            }
        } else {
            out += std::string(s.substr(k, semi - k + 1));
        }
        k = semi;
    }
    return out;
}

std::string localName(std::string_view n) {
    auto colon = n.find(':');
    return std::string(colon == std::string_view::npos ? n : n.substr(colon + 1));
}

}  // namespace

std::variant<Nuspec, std::string> ParseNuspec(std::string_view xml) {
    Nuspec n;
    std::vector<std::string> stack;
    std::string text;  // of the element being read
    bool root = false;
    std::size_t k = 0;
    if (xml.starts_with("\xEF\xBB\xBF")) k = 3;
    auto bad = [](std::string why) { return std::variant<Nuspec, std::string>(std::in_place_index<1>, "it isn't valid XML: " + why); };
    auto path = [&] {
        std::string p;
        for (const auto& s : stack) p += "/" + s;
        return p;
    };
    while (k < xml.size()) {
        if (xml[k] != '<') {
            std::size_t lt = xml.find('<', k);
            std::string_view chunk = xml.substr(k, lt == std::string_view::npos ? std::string_view::npos : lt - k);
            if (stack.empty() && !trim(chunk).empty()) return bad("text outside the root element");
            text += decodeEntities(chunk);
            if (lt == std::string_view::npos) break;
            k = lt;
            continue;
        }
        if (xml.substr(k).starts_with("<!--")) {
            std::size_t end = xml.find("-->", k + 4);
            if (end == std::string_view::npos) return bad("a comment isn't closed");
            k = end + 3;
            continue;
        }
        if (xml.substr(k).starts_with("<![CDATA[")) {
            std::size_t end = xml.find("]]>", k + 9);
            if (end == std::string_view::npos) return bad("a CDATA section isn't closed");
            text += std::string(xml.substr(k + 9, end - k - 9));
            k = end + 3;
            continue;
        }
        if (xml.substr(k).starts_with("<?") || xml.substr(k).starts_with("<!")) {
            std::size_t end = xml.find('>', k);
            if (end == std::string_view::npos) return bad("a declaration isn't closed");
            k = end + 1;
            continue;
        }
        // A tag: find its end, outside quoted attribute values.
        std::size_t end = k + 1;
        char q = 0;
        for (; end < xml.size(); ++end) {
            if (q) {
                if (xml[end] == q) q = 0;
            } else if (xml[end] == '"' || xml[end] == '\'') {
                q = xml[end];
            } else if (xml[end] == '>') {
                break;
            }
        }
        if (end >= xml.size()) return bad("a tag isn't closed");
        std::string_view tag = xml.substr(k + 1, end - k - 1);
        k = end + 1;
        if (tag.starts_with("/")) {
            std::string name = localName(trim(tag.substr(1)));
            if (stack.empty() || stack.back() != name) return bad(std::format("</{}> closes no open element", name));
            const std::string p = path();
            if (p == "/package/metadata/id") n.id = std::string(trim(text));
            if (p == "/package/metadata/version") n.version = std::string(trim(text));
            stack.pop_back();
            text.clear();
            continue;
        }
        const bool selfClosing = tag.ends_with("/");
        if (selfClosing) tag.remove_suffix(1);
        std::size_t ne = 0;
        while (ne < tag.size() && !std::isspace(static_cast<unsigned char>(tag[ne]))) ++ne;
        std::string name = localName(tag.substr(0, ne));
        if (name.empty()) return bad("a tag has no name");
        // Its attributes.
        std::map<std::string, std::string> attrs;
        for (std::size_t a = ne; a < tag.size();) {
            while (a < tag.size() && std::isspace(static_cast<unsigned char>(tag[a]))) ++a;
            if (a >= tag.size()) break;
            std::size_t eq = tag.find('=', a);
            if (eq == std::string_view::npos) return bad(std::format("an attribute of <{}> has no value", name));
            std::string an = localName(trim(tag.substr(a, eq - a)));
            std::size_t vq = eq + 1;
            while (vq < tag.size() && std::isspace(static_cast<unsigned char>(tag[vq]))) ++vq;
            if (vq >= tag.size() || (tag[vq] != '"' && tag[vq] != '\'')) return bad(std::format("the attribute {} of <{}> isn't quoted", an, name));
            std::size_t ve = tag.find(tag[vq], vq + 1);
            if (ve == std::string_view::npos) return bad(std::format("the attribute {} of <{}> isn't closed", an, name));
            attrs[an] = decodeEntities(tag.substr(vq + 1, ve - vq - 1));
            a = ve + 1;
        }
        if (stack.empty()) {
            if (root) return bad("it has more than one root element");
            root = true;
        }
        stack.push_back(name);
        text.clear();
        const std::string p = path();
        if (p == "/package/metadata/dependencies/group") {
            n.has_groups = true;
            NuspecGroup g;
            if (auto it = attrs.find("targetFramework"); it != attrs.end()) g.target_framework = it->second;
            n.groups.push_back(std::move(g));
        } else if (p == "/package/metadata/dependencies/group/dependency" || p == "/package/metadata/dependencies/dependency") {
            // Dependencies outside any group: one group without a framework.
            if (p == "/package/metadata/dependencies/dependency" && n.groups.empty()) n.groups.push_back(NuspecGroup{});
            NuspecDependency d;
            if (auto it = attrs.find("id"); it != attrs.end()) d.id = it->second;
            if (auto it = attrs.find("version"); it != attrs.end()) d.range = it->second;
            if (d.id.empty()) return bad("a dependency has no id");
            n.groups.back().deps.push_back(std::move(d));
        }
        if (selfClosing) {
            stack.pop_back();
            text.clear();
        }
    }
    if (!stack.empty()) return bad(std::format("<{}> isn't closed", stack.back()));
    if (!root) return bad("it has no root element");
    if (n.id.empty() || n.version.empty()) return std::string("its metadata has no id or version");
    return n;
}

std::vector<NuspecDependency> DependenciesFor(const Nuspec& n, const Framework& target) {
    if (!n.has_groups) return n.groups.empty() ? std::vector<NuspecDependency>{} : n.groups.front().deps;
    std::vector<Framework> fws;
    std::vector<std::size_t> at;
    for (std::size_t k = 0; k < n.groups.size(); ++k) {
        if (n.groups[k].target_framework.empty()) continue;
        fws.push_back(ParseFramework(n.groups[k].target_framework));
        at.push_back(k);
    }
    if (auto best = Nearest(target, fws)) return n.groups[at[*best]].deps;
    for (const auto& g : n.groups) {
        if (g.target_framework.empty()) return g.deps;
    }
    return {};
}

std::vector<std::string> AssetFrameworks(const std::vector<std::string>& entries, std::string_view folder) {
    std::set<std::string> out;
    const std::string prefix = Lower(folder) + "/";
    for (const auto& e : entries) {
        if (!Lower(e).starts_with(prefix)) continue;
        std::string rest = e.substr(prefix.size());
        auto slash = rest.find('/');
        out.insert(slash == std::string::npos ? std::string() : rest.substr(0, slash));
    }
    return {out.begin(), out.end()};
}

std::optional<std::vector<std::string>> AssetsFor(const std::vector<std::string>& entries, std::string_view folder, const Framework& target) {
    std::vector<std::string> names = AssetFrameworks(entries, folder);
    std::vector<Framework> fws;
    std::vector<std::string> named;
    for (const auto& n : names) {
        if (n.empty()) continue;
        fws.push_back(ParseFramework(n));
        named.push_back(n);
    }
    std::optional<std::string> chosen;
    if (auto best = Nearest(target, fws)) chosen = named[*best];
    // Files directly in the folder are for any framework, when no folder
    // of a framework is compatible.
    else if (std::find(names.begin(), names.end(), std::string()) != names.end()) chosen = std::string();
    if (!chosen) return std::nullopt;
    const std::string prefix = Lower(folder) + "/" + (chosen->empty() ? std::string() : Lower(*chosen) + "/");
    std::vector<std::string> out;
    for (const auto& e : entries) {
        const std::string l = Lower(e);
        if (!l.starts_with(prefix)) continue;
        if (e.substr(prefix.size()).find('/') != std::string::npos) continue;
        if (l.ends_with(".dll")) out.push_back(e);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace jolt::dotnet
