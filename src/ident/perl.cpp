#include "ident/perl.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

namespace {

// What the interpreter prints of itself: its version, privlib, archlib,
// its vendor and site directories on one line, separated by tabs, and the
// directory of Config.pm.
constexpr const char* queryCode =
    "use Config;\n"
    "printf \"%vd\\n\", $^V;\n"
    "print \"$Config{privlibexp}\\n$Config{archlibexp}\\n\";\n"
    "print join(\"\\t\", grep { defined && length } map { $Config{$_} } qw(vendorlibexp vendorarchexp sitelibexp sitearchexp)), \"\\n\";\n"
    "my $c = $INC{'Config.pm'}; $c =~ s{/Config\\.pm$}{};\n"
    "print \"$c\\n\";\n";

std::vector<std::string> linesOf(const std::string& s) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < s.size();) {
        std::size_t nl = s.find('\n', k);
        std::string l = s.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? s.size() : nl + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        out.push_back(l);
    }
    return out;
}

std::vector<std::string> splitTabs(const std::string& s) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k <= s.size();) {
        std::size_t t = s.find('\t', k);
        std::string part = s.substr(k, t == std::string::npos ? std::string::npos : t - k);
        if (!part.empty()) out.push_back(part);
        if (t == std::string::npos) break;
        k = t + 1;
    }
    return out;
}

std::string joinTabs(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& p : v) s += (s.empty() ? "" : "\t") + p;
    return s;
}

constexpr std::string_view perlHeader = "jolt perl toolchain 1";

// QueryPerl, kept in dir between runs (IDENT-003), as cachedQueryPython
// keeps the interpreter's answer.
std::variant<PerlInfo, std::string> cachedQueryPerl(const std::string& exe, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return QueryPerl(exe, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    const std::string key = std::format("{}\nperl\n{}\n", program, exe) + DiscoveryEnvironmentKey(&env, [](std::string_view) { return false; });
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(exe) || !PathInStore(DiscoveryPath(&env))) stamps = DiscoveryFileStamp(exe);
    auto encode = [&](const PerlInfo& p) {
        std::string out;
        const std::string vs = joinTabs(p.vendor_site);
        for (std::string_view f : {perlHeader, std::string_view(Hex(HashBytes(key))), std::string_view(p.version), std::string_view(p.privlib),
                                   std::string_view(p.archlib), std::string_view(vs), std::string_view(p.configdir)}) {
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
            if (fields.size() >= 7) {
                PerlInfo p{std::string(fields[2]), std::string(fields[3]), std::string(fields[4]), splitTabs(std::string(fields[5])),
                           std::string(fields[6])};
                if (!p.version.empty() && encode(p) == text && (stamps || !os::Stat(exe).second)) return p;
            }
        }
    }
    auto q = query();
    if (auto* p = std::get_if<PerlInfo>(&q)) WriteCacheFile(file, encode(*p));
    return q;
}

}  // namespace

const std::vector<std::string>& PerlEnvironmentVariables() {
    static const std::vector<std::string> v = {"PERL5LIB", "PERLLIB", "PERL5OPT"};
    return v;
}

std::variant<PerlInfo, std::string> QueryPerl(const std::string& exe, const EnvOverlay& env) {
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.unset = PerlEnvironmentVariables();
    o.with_stderr = true;
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({exe, "-e", queryCode}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} can't be asked for its version{}", exe, first.empty() ? std::string() : ": " + first);
    }
    auto lines = linesOf(*out);
    if (lines.size() < 5 || lines[0].empty() || lines[1].empty() || lines[2].empty()) {
        return std::format("{} printed \"{}\", not its version and library directories", exe, *out);
    }
    return PerlInfo{lines[0], lines[1], lines[2], splitTabs(lines[3]), lines[4]};
}

std::vector<std::string> PerlCoreDirs(const PerlInfo& info) {
    std::vector<std::string> roots = {info.privlib};
    auto add = [&](const std::string& d) {
        if (d.empty() || std::find(roots.begin(), roots.end(), d) != roots.end()) return;
        // Not one of its vendor or site directories.
        if (std::find(info.vendor_site.begin(), info.vendor_site.end(), d) != info.vendor_site.end()) return;
        roots.push_back(d);
    };
    add(info.archlib);
    add(info.configdir);
    return roots;
}

std::variant<Digest, std::string> PerlIdentity(const std::string& exe, const PerlInfo& info, const std::string& libperl, WorkspaceIndex& index,
                                               std::vector<std::string>* dirs) {
    auto exeHash = index.Hash(exe);
    if (!exeHash) return std::format("the perl toolchain's interpreter {} can't be read", exe);
    std::optional<Digest> libHash;
    if (!libperl.empty()) {
        libHash = index.Hash(libperl);
        if (!libHash) return std::format("the perl toolchain's library {} can't be read", libperl);
    }
    // Its vendor and site directories aren't part of it, below a core
    // directory either (PERL-001 rule 2).
    std::vector<std::string> excluded = info.vendor_site;
    std::vector<Digest> trees;
    if (dirs) dirs->clear();
    for (const auto& root : PerlCoreDirs(info)) {
        std::vector<std::string> found;
        auto skip = [&](const std::string& name) {
            if (name == "site_perl" || name == "vendor_perl") return true;
            for (const auto& x : excluded) {
                if (x.starts_with(root + "/") && filepath::Base(x).str() == name) return true;
            }
            return false;
        };
        auto id = TreeIdentity(root, index, &found, "the perl toolchain", "core library", [](Encoder&) {}, skip);
        if (auto* e = std::get_if<std::string>(&id)) return *e;
        trees.push_back(std::get<Digest>(id));
        if (dirs) dirs->insert(dirs->end(), found.begin(), found.end());
    }
    Hasher h;
    Encoder e(h);
    e.Field("perl-toolchain");
    e.String("perl");
    e.String(info.version);
    e.Bytes(*exeHash);
    e.List(trees.size());
    for (const auto& t : trees) e.Bytes(t);
    e.Bool(libHash.has_value());
    if (libHash) e.Bytes(*libHash);
    return h.Final();
}

Digest PerlNixIdentity(const std::string& version, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-perl-toolchain");
    e.String("perl");
    e.String(version);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

Digest PerlModulesIdentity(const Digest& interpreter, const std::string& modules) {
    Hasher h;
    Encoder e(h);
    e.Field("perl-toolchain-modules");
    e.Bytes(interpreter);
    e.String(modules);
    return h.Final();
}

namespace {

// The shared objects below dir (the XS modules of a core library
// directory, as auto/Compress/Raw/Zlib/Zlib.so), not following links.
void sharedObjects(const std::string& dir, std::vector<std::string>& out) {
    std::vector<std::string> pending{dir};
    while (!pending.empty()) {
        const std::string d = pending.back();
        pending.pop_back();
        auto [entries, err] = os::ReadDir(d);
        for (const auto& entry : entries) {
            const std::string name = entry->Name().str();
            const std::string path = d + "/" + name;
            if (entry->IsDir()) {
                if (name != "site_perl" && name != "vendor_perl") pending.push_back(path);
                continue;
            }
            if (name.ends_with(".so")) out.push_back(path);
        }
    }
}

}  // namespace

std::variant<PerlToolchain, std::string> DiscoverPerl(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir, const EnvOverlay& env,
                                                      const std::string& nix_store_path, bool probe, bool* discovered) {
    PerlToolchain t;
    auto [real, err] = CanonicalPath(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, ErrorMessage(err));
    t.exe = real;
    auto q = cachedQueryPerl(t.exe, env, cache_dir, probe, discovered);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    const PerlInfo& info = std::get<PerlInfo>(q);
    t.version = info.version;
    if (InNixStore(t.exe)) {
        // Its @INC is the one it was built with, in its closure (rule 3).
        auto closure = StoreClosureOf(t.exe, "the perl toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<std::string>>(closure);
        t.identity = PerlNixIdentity(t.version, t.store_paths);
        return t;
    }
    // The libperl it loads, if it loads one.
    for (const auto& lib : SharedLibraries(t.exe)) {
        if (filepath::Base(lib).str().starts_with("libperl")) {
            auto [lreal, lerr] = CanonicalPath(lib);
            t.libperl = lerr ? lib : lreal;
        }
    }
    auto id = PerlIdentity(t.exe, info, t.libperl, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    if (!t.libperl.empty()) t.dirs.push_back(t.libperl);
    // The shared libraries its XS modules load, such as the libz of
    // Compress::Raw::Zlib, which Archive::Tar reads .tar.gz with: a job
    // reads them as it reads libperl, and they count in its identity as
    // libperl does (PERL-001 rule 2).
    std::vector<std::string> objects;
    sharedObjects(info.archlib, objects);
    if (!info.configdir.empty() && info.configdir != info.archlib) sharedObjects(info.configdir, objects);
    std::vector<std::string> libs;
    for (const auto& o : objects) {
        for (const auto& lib : SharedLibraries(o, t.exe)) {
            auto [lreal, lerr] = CanonicalPath(lib);
            const std::string l = lerr ? lib : lreal;
            if (l == t.libperl || std::find(libs.begin(), libs.end(), l) != libs.end()) continue;
            libs.push_back(l);
            // The name the loader finds it by, often a link to it.
            if (l != lib) t.dirs.push_back(lib);
        }
    }
    if (!libs.empty()) {
        std::sort(libs.begin(), libs.end());
        Hasher h;
        Encoder e(h);
        e.Field("perl-toolchain-libraries");
        e.Bytes(t.identity);
        e.List(libs.size());
        for (const auto& l : libs) {
            auto hash = index.Hash(l);
            if (!hash) return std::format("the perl toolchain's library {} can't be read", l);
            e.String(l);
            e.Bytes(*hash);
            t.dirs.push_back(l);
        }
        t.identity = h.Final();
    }
    return t;
}

}  // namespace jolt::ident
