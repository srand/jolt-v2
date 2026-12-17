#include "ident/rust.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

bool isRegular(const std::string& p) {
    auto [st, err] = os::Stat(p);
    return !err && st->Mode().IsRegular();
}

bool isDirectory(const std::string& p) {
    auto [st, err] = os::Stat(p);
    return !err && st->Mode().IsDir();
}

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

}  // namespace

RustInfo ParseRustcVersion(const std::string& text) {
    RustInfo r;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string l = trimmed(text.substr(k, nl == std::string::npos ? std::string::npos : nl - k));
        k = nl == std::string::npos ? text.size() : nl + 1;
        if (l.starts_with("release: ")) r.version = l.substr(9);
        if (l.starts_with("host: ")) r.host = l.substr(6);
    }
    return r;
}

std::variant<RustInfo, std::string> QueryRust(const std::string& exe, const EnvOverlay& env) {
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.with_stderr = true;
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({exe, "-vV"}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} -vV failed{}", exe, first.empty() ? std::string() : ": " + first);
    }
    RustInfo r = ParseRustcVersion(*out);
    if (r.version.empty() || r.host.empty()) return std::format("{} -vV printed \"{}\", not a release and a host", exe, trimmed(*out));
    o.with_stderr = false;
    auto sysroot = Output({exe, "--print", "sysroot"}, o);
    if (!sysroot || trimmed(*sysroot).empty()) return std::format("{} --print sysroot failed", exe);
    r.sysroot = trimmed(*sysroot);
    return r;
}

std::variant<Digest, std::string> RustIdentity(const std::string& version, const std::string& host, const std::string& sysroot,
                                               const std::string& cargo, WorkspaceIndex& index, std::vector<std::string>* dirs,
                                               const std::string& rustdoc) {
    auto tree = TreeIdentity(sysroot, index, dirs, "the rust toolchain", "sysroot", [&](Encoder& e) {
        e.Field("rust-toolchain");
        e.String("rust");
        e.String(version);
        e.String(host);
    });
    if (auto* e = std::get_if<std::string>(&tree)) return *e;
    Hasher h;
    Encoder e(h);
    e.Field("rust-toolchain-cargo");
    e.Bytes(std::get<Digest>(tree));
    // cargo, when the sysroot doesn't hold it.
    auto [rel, rerr] = filepath::Rel(sysroot, cargo);
    const bool inside = !rerr && rel.str() != ".." && !rel.str().starts_with("../");
    e.Bool(!inside);
    if (!inside) {
        auto hc = index.Hash(cargo);
        if (!hc) return std::format("the rust toolchain's cargo {} can't be read", cargo);
        e.Bytes(*hc);
        if (dirs) dirs->push_back(filepath::Dir(cargo).str());
    }
    // rustdoc, when the sysroot doesn't hold it (RUST-001 rule 1).
    if (!rustdoc.empty()) {
        auto [drel, derr] = filepath::Rel(sysroot, rustdoc);
        if (derr || drel.str() == ".." || drel.str().starts_with("../")) {
            auto hd = index.Hash(rustdoc);
            if (!hd) return std::format("the rust toolchain's rustdoc {} can't be read", rustdoc);
            e.Field("rustdoc");
            e.Bytes(*hd);
            if (dirs) dirs->push_back(filepath::Dir(rustdoc).str());
        }
    }
    return h.Final();
}

bool IsDistroSysroot(const std::string& sysroot) { return filepath::Clean(sysroot).str() == "/usr"; }

std::vector<std::string> RustToolchainLibraries(const std::string& rustc, const std::vector<std::string>& loaded) {
    std::vector<std::string> out;
    auto add = [&](const std::string& p) {
        if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    };
    std::vector<std::string> needing = {rustc};
    for (const auto& p : loaded) {
        const std::string name = filepath::Base(p).str();
        if (name.starts_with("librustc_driver")) {
            add(p);
            needing.push_back(p);
        } else if (name.starts_with("libstd-") && name.find(".so") != std::string::npos) {
            add(p);
        }
    }
    // What rustc and librustc_driver name as needed (DT_NEEDED), such as a
    // separately packaged libLLVM, at the paths the loader resolved them
    // to.
    for (const auto& f : needing) {
        for (const auto& n : NeededLibraries(f)) {
            for (const auto& p : loaded) {
                if (filepath::Base(p).str() == n) add(p);
            }
        }
    }
    return out;
}

std::variant<Digest, std::string> RustDistroIdentity(const std::string& version, const std::string& host, const std::string& sysroot,
                                                     const std::string& rustc, const std::string& cargo, const std::vector<std::string>& libraries,
                                                     WorkspaceIndex& index, std::vector<std::string>* dirs, const std::string& rustdoc) {
    Hasher h;
    Encoder e(h);
    e.Field("rust-toolchain-distro");
    e.String("rust");
    e.String(version);
    e.String(host);
    for (const auto& [what, p] : {std::pair{"rustc", &rustc}, std::pair{"cargo", &cargo}}) {
        auto hp = index.Hash(*p);
        if (!hp) return std::format("the rust toolchain's {} {} can't be read", what, *p);
        e.Bytes(*hp);
    }
    // rustdoc beside rustc, or that there is none (RUST-001 rule 1, S14).
    e.Bool(!rustdoc.empty());
    if (!rustdoc.empty()) {
        auto hd = index.Hash(rustdoc);
        if (!hd) return std::format("the rust toolchain's rustdoc {} can't be read", rustdoc);
        e.Bytes(*hd);
    }
    // <sysroot>/lib/rustlib/, as a sysroot is hashed.
    const std::string rustlib = filepath::Join(sysroot, "lib", "rustlib").str();
    const bool has = isDirectory(rustlib);
    e.Bool(has);
    if (has) {
        auto tree = TreeIdentity(rustlib, index, dirs, "the rust toolchain", "lib/rustlib", [&](Encoder& te) { te.Field("rust-toolchain-rustlib"); });
        if (auto* err = std::get_if<std::string>(&tree)) return *err;
        e.Bytes(std::get<Digest>(tree));
    } else if (dirs) {
        dirs->clear();
    }
    // The toolchain's shared libraries, by file name.
    std::vector<std::pair<std::string, std::string>> libs;
    for (const auto& p : libraries) libs.emplace_back(filepath::Base(p).str(), p);
    std::sort(libs.begin(), libs.end());
    e.List(libs.size());
    for (const auto& [name, p] : libs) {
        auto hl = index.Hash(p);
        if (!hl) return std::format("the rust toolchain's library {} can't be read", p);
        e.String(name);
        e.Bytes(*hl);
    }
    return h.Final();
}

Digest RustNixIdentity(const std::string& version, const std::string& host, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-rust-toolchain");
    e.String("rust");
    e.String(version);
    e.String(host);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

Digest RustTargetIdentity(const Digest& toolchain, const std::string& target) {
    Hasher h;
    Encoder e(h);
    e.Field("rust-toolchain-target");
    e.Bytes(toolchain);
    e.String(target);
    return h.Final();
}

Digest RustHostLinkerIdentity(const Digest& toolchains, const Digest& host) {
    Hasher h;
    Encoder e(h);
    e.Field("rust-host-linker");
    e.Bytes(toolchains);
    e.Bytes(host);
    return h.Final();
}

Digest RustJobIdentity(const Digest& rust, const std::string& target, const std::optional<Digest>& cxx, const std::optional<Digest>& host) {
    Digest id = RustTargetIdentity(rust, target);
    if (cxx) {
        Hasher h;
        Encoder e(h);
        e.Field("rust-cxx-toolchains");
        e.Bytes(id);
        e.Bytes(*cxx);
        id = h.Final();
    }
    if (host) id = RustHostLinkerIdentity(id, *host);
    return id;
}

namespace {

bool rustupBase(const std::string& real) {
    const std::string base = filepath::Base(real).str();
    return base == "rustup" || base == "rustup-init";
}

}  // namespace

bool IsRustupProxy(const std::string& exe) {
    auto [real, err] = CanonicalPath(exe);
    return !err && rustupBase(real);
}

namespace {

constexpr std::string_view rustHeader = "jolt rust toolchain 1";

// QueryRust, kept in dir between runs (IDENT-003, DiscoverRust).
std::variant<RustInfo, std::string> cachedQueryRust(const std::string& rustc, const std::string& cargo, const EnvOverlay& env,
                                                    const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return QueryRust(rustc, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    // rustup's proxy picks the toolchain by settings the key doesn't
    // hold: never kept (rule 8).
    if (IsRustupProxy(rustc) || IsRustupProxy(cargo)) return query();
    // rustup's proxies and cargo read RUSTUP_ and CARGO_ variables, rustc
    // RUSTC_ and RUSTFLAGS (rule 2).
    const std::string key = std::format("{}\nrust\n{}\n{}\n", program, rustc, cargo) +
                            DiscoveryEnvironmentKey(&env, [](std::string_view n) { return n.starts_with("RUST") || n.starts_with("CARGO"); });
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(rustc) || !InNixStore(cargo) || !PathInStore(DiscoveryPath(&env))) {
        stamps = DiscoveryFileStamp(rustc) + "\n" + DiscoveryFileStamp(cargo);
    }
    auto encode = [&](const RustInfo& r) {
        std::string out;
        for (std::string_view f : {rustHeader, std::string_view(Hex(HashBytes(key))), std::string_view(r.version), std::string_view(r.host),
                                   std::string_view(r.sysroot)}) {
            out += f;
            out += '\0';
        }
        if (stamps) out += *stamps + '\0';
        return out;
    };
    if (!probe) {
        if (auto [data, err] = os::ReadFile(file); !err) {
            std::string_view text = gopp::asStringView(data);
            std::vector<std::string_view> fields;
            for (std::size_t k = 0; k < text.size();) {
                std::size_t end = text.find('\0', k);
                if (end == std::string_view::npos) break;
                fields.push_back(text.substr(k, end - k));
                k = end + 1;
            }
            RustInfo r;
            if (fields.size() >= 5) {
                r.version = std::string(fields[2]);
                r.host = std::string(fields[3]);
                r.sysroot = std::string(fields[4]);
            }
            // One in the Nix store while its programs and sysroot exist
            // (rule 3); any other while its stamps are as they were (rule 4).
            if (!r.version.empty() && !r.host.empty() && !r.sysroot.empty() && encode(r) == text && isDirectory(r.sysroot) &&
                (stamps || (isRegular(rustc) && isRegular(cargo)))) {
                return r;
            }
        }
    }
    auto q = query();
    if (auto* r = std::get_if<RustInfo>(&q)) WriteCacheFile(file, encode(*r));
    return q;
}

}  // namespace

std::variant<RustToolchain, std::string> DiscoverRust(const std::string& rustc_exe, const std::string& cargo_exe, WorkspaceIndex& index,
                                                      const std::string& cache_dir, const EnvOverlay& env, const std::string& nix_store_path,
                                                      bool probe, bool* discovered) {
    RustToolchain t;
    auto q = cachedQueryRust(rustc_exe, cargo_exe, env, cache_dir, probe, discovered);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    const RustInfo& info = std::get<RustInfo>(q);
    t.version = info.version;
    t.host = info.host;
    auto [sysroot, serr] = CanonicalPath(info.sysroot);
    if (serr) return std::format("the sysroot {} of {} can't be resolved: {}", info.sysroot, rustc_exe, ErrorMessage(serr));
    t.sysroot = sysroot;
    // The programs found, their links followed; for rustup's proxies, which
    // choose a toolchain by the user's settings that a job doesn't have,
    // those of the sysroot. (A Nix rustc is a wrapper that passes its
    // sysroot, which the program it wraps doesn't default to.)
    for (auto [name, found, to] : {std::tuple{"rustc", &rustc_exe, &t.rustc}, std::tuple{"cargo", &cargo_exe, &t.cargo}}) {
        auto [real, err] = CanonicalPath(*found);
        if (err) return std::format("{} can't be resolved: {}", *found, ErrorMessage(err));
        const std::string own = filepath::Join(t.sysroot, "bin", name).str();
        if (rustupBase(real) && isRegular(own)) {
            auto [r, rerr] = CanonicalPath(own);
            if (rerr) return std::format("{} can't be resolved: {}", own, ErrorMessage(rerr));
            real = r;
        }
        *to = real;
    }
    // The rustdoc beside rustc, which cargo's doc tests run (RUST-001
    // rules 1 and 3).
    if (const std::string doc = filepath::Join(filepath::Dir(t.rustc), "rustdoc").str(); isRegular(doc)) t.rustdoc = doc;
    if (InNixStore(t.rustc)) {
        std::set<std::string> paths;
        std::vector<std::string> exes = {t.rustc, t.cargo};
        if (!t.rustdoc.empty() && InNixStore(t.rustdoc)) exes.push_back(t.rustdoc);
        for (const auto& exe : exes) {
            if (!InNixStore(exe)) return std::format("the rust toolchain's rustc {} is in the Nix store, but its cargo {} isn't", t.rustc, exe);
            auto closure = StoreClosureOf(exe, "the rust toolchain", cache_dir, nix_store_path);
            if (auto* e = std::get_if<std::string>(&closure)) return *e;
            for (auto& p : std::get<std::vector<std::string>>(closure)) paths.insert(p);
        }
        t.store_paths.assign(paths.begin(), paths.end());
        t.identity = RustNixIdentity(t.version, t.host, t.store_paths);
        t.dirs = {t.sysroot};
        return t;
    }
    // A distribution's rustc, whose sysroot is /usr: its own files, not all
    // of /usr (RUST-001 rule 1).
    auto id = IsDistroSysroot(t.sysroot)
                  ? RustDistroIdentity(t.version, t.host, t.sysroot, t.rustc, t.cargo, RustToolchainLibraries(t.rustc, SharedLibraries(t.rustc)), index, &t.dirs,
                                       t.rustdoc)
                  : RustIdentity(t.version, t.host, t.sysroot, t.cargo, index, &t.dirs, t.rustdoc);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    return t;
}

namespace {

// A triple's architecture, operating system and environment, without its
// vendor (TriplesMatch).
struct TripleParts {
    std::string arch, os, env;
};

TripleParts tripleParts(const std::string& triple) {
    std::vector<std::string> parts;
    std::size_t k = 0;
    for (;;) {
        std::size_t dash = triple.find('-', k);
        parts.push_back(triple.substr(k, dash == std::string::npos ? std::string::npos : dash - k));
        if (dash == std::string::npos) break;
        k = dash + 1;
    }
    TripleParts t;
    t.arch = parts[0] == "arm64" ? std::string("aarch64") : parts[0];
    // The operating system: the first part after the architecture that
    // names one; the parts before it are the vendor's.
    auto osOf = [](const std::string& p) -> std::string {
        if (p.starts_with("darwin")) return "darwin";  // darwin24.1.0
        if (p == "mingw32") return "windows";
        for (const char* os : {"linux", "windows", "freebsd", "netbsd", "openbsd", "dragonfly", "solaris", "illumos", "android", "ios", "none",
                               "wasi", "fuchsia", "redox", "haiku", "hurd", "uefi", "cuda", "macos"}) {
            if (p == os || (p.starts_with(os) && std::isdigit(static_cast<unsigned char>(p[std::string_view(os).size()])))) {
                return std::string(os) == "macos" ? std::string("darwin") : std::string(os);
            }
        }
        return {};
    };
    std::size_t at = 1;
    while (at < parts.size() && osOf(parts[at]).empty()) ++at;
    if (at == parts.size()) {
        // No part names one: <arch>-<vendor>-<os>[-<env>] as written.
        t.os = parts.size() > 2 ? parts[2] : parts.size() > 1 ? parts[1] : std::string();
        for (std::size_t j = 3; j < parts.size(); ++j) t.env += (t.env.empty() ? "" : "-") + parts[j];
        return t;
    }
    t.os = osOf(parts[at]);
    if (parts[at] == "mingw32") t.env = "gnu";
    for (std::size_t j = at + 1; j < parts.size(); ++j) t.env += (t.env.empty() ? "" : "-") + parts[j];
    // A Linux triple without an environment is gnu's (x86_64-redhat-linux).
    if (t.os == "linux" && t.env.empty()) t.env = "gnu";
    return t;
}

}  // namespace

bool TriplesMatch(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    const TripleParts x = tripleParts(a), y = tripleParts(b);
    return x.arch == y.arch && x.os == y.os && x.env == y.env;
}

std::string TripleEnvironment(const std::string& triple) {
    if (triple.empty()) return {};
    return tripleParts(triple).env;
}

bool HasRustTarget(const RustToolchain& t, const std::string& target) {
    return isDirectory(filepath::Join(t.sysroot, "lib", "rustlib", target, "lib").str());
}

}  // namespace jolt::ident
