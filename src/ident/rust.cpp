#include "ident/rust.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = gopp::filepath;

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
                                               const std::string& cargo, WorkspaceIndex& index, std::vector<std::string>* dirs) {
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
                                                     WorkspaceIndex& index, std::vector<std::string>* dirs) {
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

std::variant<RustToolchain, std::string> DiscoverRust(const std::string& rustc_exe, const std::string& cargo_exe, WorkspaceIndex& index,
                                                      const std::string& cache_dir, const EnvOverlay& env, const std::string& nix_store_path) {
    RustToolchain t;
    auto q = QueryRust(rustc_exe, env);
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
        const std::string base = filepath::Base(real).str();
        const std::string own = filepath::Join(t.sysroot, "bin", name).str();
        if ((base == "rustup" || base == "rustup-init") && isRegular(own)) {
            auto [r, rerr] = CanonicalPath(own);
            if (rerr) return std::format("{} can't be resolved: {}", own, ErrorMessage(rerr));
            real = r;
        }
        *to = real;
    }
    if (InNixStore(t.rustc)) {
        std::set<std::string> paths;
        for (const auto& exe : {t.rustc, t.cargo}) {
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
                  ? RustDistroIdentity(t.version, t.host, t.sysroot, t.rustc, t.cargo, RustToolchainLibraries(t.rustc, SharedLibraries(t.rustc)), index, &t.dirs)
                  : RustIdentity(t.version, t.host, t.sysroot, t.cargo, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    return t;
}

bool HasRustTarget(const RustToolchain& t, const std::string& target) {
    return isDirectory(filepath::Join(t.sysroot, "lib", "rustlib", target, "lib").str());
}

}  // namespace jolt::ident
