#include "node/npm.hpp"
#include "files/paths.hpp"

#include <gopp/crypto/sha512.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace jolt::node {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

std::string str(const gopp::json::Value& v) { return v.IsString() ? v.AsString().str() : std::string(); }

const gopp::json::Value* member(const gopp::json::Value& o, std::string_view key) {
    if (!o.IsObject()) return nullptr;
    const auto& obj = o.AsObject();
    auto it = obj.find(key);
    return it == obj.end() ? nullptr : &it->second;
}

std::optional<std::string> readAll(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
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

// The scheme and host of an https URL, as https://host[:port]/, and its
// path after that; nothing for another URL.
std::optional<std::pair<std::string, std::string>> splitURL(const std::string& url) {
    if (!url.starts_with("https://")) return std::nullopt;
    std::size_t slash = url.find('/', 8);
    if (slash == std::string::npos) return std::pair{url + "/", std::string()};
    return std::pair{url.substr(0, slash + 1), url.substr(slash + 1)};
}

// Whether a relative path stays below its directory.
bool below(const std::string& rel) {
    if (rel.empty() || rel.starts_with("/") || (rel.size() > 1 && rel[1] == ':')) return false;
    int depth = 0;
    std::size_t k = 0;
    while (k <= rel.size()) {
        std::size_t s = rel.find('/', k);
        if (s == std::string::npos) s = rel.size();
        std::string part = rel.substr(k, s - k);
        if (part == "..") {
            if (--depth < 0) return false;
        } else if (!part.empty() && part != ".") {
            ++depth;
        }
        k = s + 1;
    }
    return true;
}

}  // namespace

std::variant<std::string, std::string> RegistryURL(const std::string& value) {
    using R = std::variant<std::string, std::string>;
    if (value.empty()) return R(std::in_place_index<0>, DefaultRegistry);
    if (!value.starts_with("https://") || value.size() == std::string_view("https://").size() || value.find_first_of(" \t\r\n") != std::string::npos) {
        return R(std::in_place_index<1>, std::format("npm_config_registry is \"{}\", which isn't an https:// URL", value));
    }
    std::string url = value;
    if (!url.ends_with("/")) url += "/";
    return R(std::in_place_index<0>, url);
}

std::variant<Lock, std::string> ParseLock(std::string_view text) {
    gopp::json::Value v;
    if (auto err = gopp::json::Unmarshal(text, &v)) return std::format("it isn't valid JSON: {}", err.Error().str());
    if (!v.IsObject()) return std::string("it isn't a JSON object");
    Lock lock;
    const auto* lv = member(v, "lockfileVersion");
    if (!lv || !lv->IsNumber() || (lv->AsNumber() != 2 && lv->AsNumber() != 3)) {
        std::string found = !lv ? std::string("none") : lv->IsNumber() ? std::format("{}", lv->AsNumber()) : std::string("not a number");
        return std::format("its lockfileVersion is {}; Jolt reads lockfileVersion 2 and 3, which npm 7 and later write", found);
    }
    lock.version = static_cast<int>(lv->AsNumber());
    const auto* packages = member(v, "packages");
    if (!packages || !packages->IsObject()) return std::string("it has no \"packages\" object");
    for (const auto& [key, e] : packages->AsObject()) {
        if (key.empty()) continue;  // the project itself
        if (!e.IsObject()) return std::format("the entry \"{}\" isn't an object", key.str());
        LockedPackage p;
        p.key = key.str();
        if (const auto* n = member(e, "name")) p.name = str(*n);
        if (p.name.empty()) {
            const std::string k = p.key;
            auto at = k.rfind("node_modules/");
            p.name = at == std::string::npos ? filepath::Base(k).str() : k.substr(at + 13);
        }
        if (const auto* x = member(e, "version")) p.version = str(*x);
        if (const auto* x = member(e, "resolved")) p.resolved = str(*x);
        if (const auto* x = member(e, "integrity")) p.integrity = str(*x);
        if (const auto* x = member(e, "link")) p.link = x->IsBool() && x->AsBool();
        if (const auto* x = member(e, "inBundle")) p.bundled = x->IsBool() && x->AsBool();
        for (const char* f : {"optional", "devOptional"}) {
            if (const auto* x = member(e, f); x && x->IsBool() && x->AsBool()) p.optional = true;
        }
        auto names = [&](const char* f, std::vector<std::string>& to) {
            const auto* x = member(e, f);
            if (!x) return;
            if (x->IsString()) {
                to.push_back(str(*x));
            } else if (x->IsArray()) {
                for (const auto& y : x->AsArray()) to.push_back(str(y));
            }
        };
        names("os", p.os);
        names("cpu", p.cpu);
        lock.packages.push_back(std::move(p));
    }
    return lock;
}

std::variant<std::vector<std::string>, std::string> Workspaces(std::string_view package_json) {
    gopp::json::Value v;
    if (auto err = gopp::json::Unmarshal(package_json, &v)) return std::format("it isn't valid JSON: {}", err.Error().str());
    if (!v.IsObject()) return std::string("it isn't a JSON object");
    std::vector<std::string> out;
    const auto* w = member(v, "workspaces");
    if (!w) return out;
    const gopp::json::Value* list = w;
    if (w->IsObject()) list = member(*w, "packages");
    if (!list || !list->IsArray()) return std::string("its workspaces isn't a list of directories");
    for (const auto& e : list->AsArray()) {
        if (!e.IsString()) return std::string("its workspaces isn't a list of directories");
        out.push_back(e.AsString().str());
    }
    return out;
}

std::optional<std::vector<std::string>> Scripts(std::string_view package_json) {
    gopp::json::Value v;
    if (gopp::json::Unmarshal(package_json, &v) || !v.IsObject()) return std::nullopt;
    std::vector<std::string> out;
    if (const auto* s = member(v, "scripts"); s && s->IsObject()) {
        for (const auto& [k, x] : s->AsObject()) out.push_back(k.str());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string> Sha512Of(std::string_view integrity) {
    std::size_t k = 0;
    while (k < integrity.size()) {
        while (k < integrity.size() && (integrity[k] == ' ' || integrity[k] == '\t' || integrity[k] == '\n')) ++k;
        std::size_t end = k;
        while (end < integrity.size() && integrity[end] != ' ' && integrity[end] != '\t' && integrity[end] != '\n') ++end;
        std::string_view h = integrity.substr(k, end - k);
        if (h.starts_with("sha512-")) {
            std::string v(h.substr(7));
            // An option after "?" isn't part of the hash.
            if (auto q = v.find('?'); q != std::string::npos) v.resize(q);
            return v;
        }
        k = end;
    }
    return std::nullopt;
}

std::optional<std::string> ContentPath(const std::string& sha512) {
    auto [raw, err] = gopp::base64::StdEncoding.DecodeString(sha512);
    if (err || raw.size() != 64) return std::nullopt;
    const std::string hex = hexOf(std::span<const gopp::byte>(raw.data(), raw.size()));
    return std::format("_cacache/content-v2/sha512/{}/{}/{}", hex.substr(0, 2), hex.substr(2, 2), hex.substr(4));
}

std::string Sha512Base64(std::string_view data) {
    auto sum = gopp::sha512::Sum512(data);
    return gopp::base64::StdEncoding.EncodeToString(sum).str();
}

std::string NpmOs(const std::string& os) {
    if (os == "macos") return "darwin";
    if (os == "windows") return "win32";
    return os;
}

std::string NpmCpu(const std::string& arch) {
    if (arch == "amd64") return "x64";
    if (arch == "386") return "ia32";
    return arch;
}

bool PlatformAllows(const std::vector<std::string>& list, const std::string& value) {
    bool positive = false, listed = false;
    for (const auto& v : list) {
        if (v.starts_with("!")) {
            if (v.substr(1) == value) return false;
        } else {
            positive = true;
            if (v == value) listed = true;
        }
    }
    return !positive || listed;
}

std::variant<std::vector<Tarball>, std::string> Plan(const Lock& lock, const std::string& registry, const std::string& os, const std::string& cpu) {
    std::vector<Tarball> out;
    std::set<std::string> seen;
    for (const auto& p : lock.packages) {
        const std::string what = std::format("the package {} {}", p.name, p.version.empty() ? std::string("(no version)") : p.version);
        if (p.bundled) continue;  // inside its parent's tarball
        // An optional package for another platform (rule 3).
        if (p.optional && ((!os.empty() && !PlatformAllows(p.os, os)) || (!cpu.empty() && !PlatformAllows(p.cpu, cpu)))) continue;
        // A directory of the project, as an npm workspace's: its own files.
        if (p.key.find("node_modules/") == std::string::npos) {
            if (!below(p.key)) return std::format("{}: the lock's entry \"{}\" names a directory outside the project", what, p.key);
            continue;
        }
        // A link to a directory of the project, as an npm workspace: it
        // must name one below the project's directory.
        if (p.link || p.resolved.starts_with("file:") || p.resolved.starts_with("link:")) {
            std::string target = p.resolved;
            if (target.starts_with("file:")) target = target.substr(5);
            else if (target.starts_with("link:")) target = target.substr(5);
            if (!p.link && target.ends_with(".tgz")) {
                return std::format("{}: its resolved {} is a tarball file, which Jolt doesn't fetch; only registry packages are supported", what, p.resolved);
            }
            if (!below(target)) return std::format("{}: its resolved {} names a directory outside the project", what, p.resolved);
            continue;
        }
        if (p.resolved.starts_with("git") || p.resolved.starts_with("github:") || p.resolved.starts_with("gitlab:") ||
            p.resolved.starts_with("bitbucket:") || p.resolved.find(".git#") != std::string::npos) {
            return std::format("{}: it is a dependency from git ({}), which Jolt doesn't fetch; only registry packages are supported", what, p.resolved);
        }
        // An entry below a link's directory without a version of its own
        // is that workspace's, which the link covers.
        if (p.resolved.empty() && p.version.empty()) continue;
        if (p.integrity.empty()) return std::format("{}: the entry has no integrity", what);
        auto sha = Sha512Of(p.integrity);
        if (!sha) return std::format("{}: the entry's integrity {} has no sha512 hash; Jolt checks packages by their sha512", what, p.integrity);
        std::string url;
        if (p.resolved.empty()) {
            // The registry's tarball of the version.
            std::string base = p.name;
            if (auto slash = base.rfind('/'); slash != std::string::npos) base = base.substr(slash + 1);
            url = std::format("{}{}/-/{}-{}.tgz", registry, p.name, base, p.version);
        } else {
            auto parts = splitURL(p.resolved);
            if (!parts) return std::format("{}: its resolved {} isn't an https URL of the registry {}", what, p.resolved, registry);
            const std::string host = parts->first.substr(8, parts->first.size() - 9);
            if (host == PublicRegistryHost) {
                url = registry + parts->second;
            } else if (p.resolved.starts_with(registry)) {
                url = p.resolved;
            } else {
                return std::format("{}: its resolved {} is outside the registry {}", what, p.resolved, registry);
            }
        }
        if (!seen.insert(*sha).second) continue;
        out.push_back(Tarball{p.name, p.version, url, *sha});
    }
    return out;
}

std::optional<std::string> FetchTarballs(const std::vector<Tarball>& tarballs, const std::string& dir, const std::string& tmp, const download::Options& o) {
    (void)gos::MkdirAll(dir, 0777);
    (void)gos::MkdirAll(tmp, 0777);
    std::size_t n = 0;
    for (const auto& t : tarballs) {
        const std::string what = std::format("the package {} {}", t.name, t.version);
        auto rel = ContentPath(t.sha512);
        if (!rel) return std::format("{}: its integrity sha512-{} isn't a sha512 hash", what, t.sha512);
        const std::string file = filepath::Join(tmp, std::format("{}.tgz", n++)).str();
        download::Job j;
        j.method = "GET";
        j.url = t.url;
        j.redirect = "follow";
        if (auto err = download::Fetch(j, file, o)) return std::format("{}: {}", what, *err);
        auto data = readAll(file);
        if (!data) return std::format("{}: can't read {}", what, file);
        const std::string actual = Sha512Base64(*data);
        if (actual != t.sha512) {
            return std::format("{}: the tarball fetched from {} has the integrity sha512-{}, but package-lock.json pins sha512-{}", what, t.url, actual,
                               t.sha512);
        }
        const std::string to = filepath::Join(dir, *rel).str();
        (void)gos::MkdirAll(filepath::Dir(to).str(), 0777);
        if (gos::Rename(file, to)) {
            if (gos::WriteFile(to, *data, 0666)) return std::format("{}: can't write {}", what, to);
            (void)gos::Remove(file);
        }
    }
    return std::nullopt;
}

}  // namespace jolt::node
