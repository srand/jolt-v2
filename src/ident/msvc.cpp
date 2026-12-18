#include "ident/msvc.hpp"
#include "files/paths.hpp"

#include "dsl/config.hpp"
#include "files/sys.hpp"
#include "ident/run.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <cctype>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

namespace {

// What provides what a build misses (rule 6).
constexpr const char* Provides =
    "; Visual Studio's or the Build Tools' \"Desktop development with C++\" workload provides it, or a task can provide an msvc toolchain "
    "(DSL-016)";

std::string trimmed(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    return std::string(s);
}

bool isDir(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}

bool isFile(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->Mode().IsRegular();
}

// A word of the form <n>.<n>[.<n>...].
bool dotted(std::string_view w) {
    if (w.empty() || !std::isdigit(static_cast<unsigned char>(w.front())) || !std::isdigit(static_cast<unsigned char>(w.back()))) return false;
    bool dot = false;
    for (std::size_t k = 0; k < w.size(); ++k) {
        if (w[k] == '.') {
            if (w[k - 1] == '.') return false;
            dot = true;
        } else if (!std::isdigit(static_cast<unsigned char>(w[k]))) {
            return false;
        }
    }
    return dot;
}

// The same path, compared as Windows compares them: without regard to case
// or the kind of slash.
std::string folded(std::string_view p) {
    std::string out;
    for (char c : p) out += c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

// p lies in dir.
bool within(std::string_view p, std::string_view dir) {
    const std::string fp = folded(p), fd = folded(dir);
    return fp.size() > fd.size() && fp.starts_with(fd) && fp[fd.size()] == '/';
}

// The files of dir whose names end in ext (lower case), sorted.
std::vector<std::string> filesEndingIn(const std::string& dir, std::string_view ext) {
    std::vector<std::string> out;
    auto [entries, err] = os::ReadDir(dir);
    for (const auto& e : entries) {
        const std::string name = e->Name().str();
        std::string lower;
        for (char c : name) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!e->IsDir() && lower.ends_with(ext)) out.push_back(filepath::Join(dir, name).str());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// What an installation's default MSVC tools are: their directory, from
// its version file.
std::optional<std::string> toolsVersionOf(const std::string& installation) {
    auto [data, err] = os::ReadFile(filepath::Join(installation, "VC", "Auxiliary", "Build", "Microsoft.VCToolsVersion.default.txt").str());
    if (err) return std::nullopt;
    std::string v = trimmed(gopp::asStringView(data));
    if (v.empty()) return std::nullopt;
    return v;
}

std::string toolsDir(const MsvcInstallation& i) { return filepath::Join(i.path, "VC", "Tools", "MSVC", i.tools_version).str(); }

std::string binDir(const MsvcInstallation& i, const std::string& host, const std::string& target) {
    return filepath::Join(toolsDir(i), "bin", "Host" + host, target).str();
}

// What cl.exe reports itself as: its banner, in English (VSLANG).
std::optional<std::string> clVersion(const std::string& cl, const MsvcMachine& m) {
    std::string failed;
    OutputOptions o;
    o.env = {{"VSLANG", "1033"}};
    o.failed_output = &failed;
    o.ctx = m.ctx;
    o.own_group = true;
    auto out = Output({cl}, o);
    return ClVersionOf(out ? *out : failed);
}

// The installationPath of each installation vswhere.exe lists, run as rule
// 1 says; or an error naming what is missing.
std::variant<std::vector<std::string>, std::string> listInstallations(const MsvcMachine& m) {
    if (m.program_files_x86.empty()) return std::format("there is no vswhere.exe: %ProgramFiles(x86)%, where it is installed, isn't set{}", Provides);
    const std::string vswhere = VswherePath(m.program_files_x86);
    if (!isFile(vswhere)) return std::format("there is no vswhere.exe at {}{}", vswhere, Provides);
    std::vector<std::string> argv{vswhere};
    for (const auto& a : VswhereArgs()) argv.push_back(a);
    std::string failed;
    OutputOptions o;
    o.with_stderr = false;
    o.failed_output = &failed;
    o.ctx = m.ctx;
    o.own_group = true;
    auto out = Output(argv, o);
    if (!out) return std::format("{} failed{}{}", vswhere, failed.empty() ? "" : ": ", trimmed(failed));
    return ParseVswhere(*out);
}

// The installations of paths whose default MSVC tools have a cl.exe for
// target, or else for host, each with that cl.exe's version.
std::vector<MsvcInstallation> withDefaultTools(const MsvcMachine& m, const std::vector<std::string>& paths, const std::string& host,
                                               const std::string& target) {
    std::vector<MsvcInstallation> found;
    for (const auto& p : paths) {
        MsvcInstallation i;
        i.path = p;
        auto v = toolsVersionOf(p);
        if (!v) continue;
        i.tools_version = *v;
        // The cl.exe for the target, or else the machine's own.
        for (const std::string& t : {target, host}) {
            if (t.empty() || host.empty()) continue;
            const std::string cl = filepath::Join(binDir(i, host, t), "cl.exe").str();
            if (!isFile(cl)) continue;
            auto version = clVersion(cl, m);
            if (!version) continue;
            i.cl = cl;
            i.cl_version = *version;
            break;
        }
        if (!i.cl.empty()) found.push_back(std::move(i));
    }
    return found;
}

// The MSVC version whose bin directory holds cl, a cl.exe of installation:
// the <version> of <installation>/VC/Tools/MSVC/<version>/bin/..., as cl
// writes it; none if cl isn't there.
std::optional<std::string> toolsVersionOfCl(std::string_view cl, std::string_view installation) {
    std::string c(cl);
    std::replace(c.begin(), c.end(), '\\', '/');
    const std::string prefix = folded(installation) + "/vc/tools/msvc/";
    if (!folded(c).starts_with(prefix)) return std::nullopt;
    const std::string rest = c.substr(prefix.size());  // folding keeps the length
    const std::size_t slash = rest.find('/');
    if (slash == 0 || slash == std::string::npos) return std::nullopt;
    if (!folded(rest.substr(slash + 1)).starts_with("bin/")) return std::nullopt;
    return rest.substr(0, slash);
}

// The file at p as rule 8's key holds it: its path, file ID (inode
// number, which Windows gives only for an open file), size and
// modification time to the nanosecond, of the file it leads to and, for a
// link, of the link itself; "-" for what can't be read.
std::string fileIdStamp(const std::string& p) {
    files::Stat_t l;
    std::string out = p + " " + (files::Lstat(p, &l) ? std::string("-") : std::format("{} {} {} {}", l.Ino, l.Size, l.Mtim.Nano(), l.Mode));
    auto [f, err] = os::Open(p);
    if (err) return out + " -\n";
    files::Stat_t st;
    out += files::Fstat(*f, &st) ? std::string(" -") : std::format(" {} {} {}", st.Ino, st.Size, st.Mtim.Nano());
    (void)f->Close();
    return out + "\n";
}

// A directory's modification time to the nanosecond, "-" if it isn't there.
std::string dirStamp(const std::string& p) {
    files::Stat_t st;
    return p + " " + (files::Stat(p, &st) ? std::string("-") : std::to_string(st.Mtim.Nano())) + "\n";
}

constexpr std::string_view stampsHeader = "jolt msvc stamps 1\n";
constexpr std::string_view installationsEnd = "end installations\n";

// What a kept discovery of spec for r is compared with before it is used
// (rule 8): first the installations vswhere.exe listed, which the check
// reads back (keptInstallations), then the stamps of the files and
// directories rule 8 names.
std::string msvcStamps(const MsvcMachine& m, const MsvcRequest& r, const std::vector<std::string>& installations, const ToolchainSpec& spec) {
    std::string out(stampsHeader);
    for (const auto& i : installations) out += "installation " + i + "\n";
    out += installationsEnd;
    out += "vswhere " + fileIdStamp(VswherePath(m.program_files_x86));
    // The Visual Studio Installer's instances, which it rewrites when it
    // installs, updates or removes an installation.
    if (!m.program_data.empty()) {
        const std::string instances =
            filepath::Join(filepath::FromOS(m.program_data).str(), "Microsoft", "VisualStudio", "Packages", "_Instances").str();
        out += "instances " + dirStamp(instances);
        auto [entries, err] = os::ReadDir(instances);
        std::vector<std::string> names;
        for (const auto& e : entries) names.push_back(e->Name().str());
        std::sort(names.begin(), names.end());
        for (const auto& n : names) out += "instance " + dirStamp(filepath::Join(instances, n).str());
    }
    // Each installation's default MSVC version, and the tools of it that
    // discovery ran or would use.
    const std::string host = MsvcArchName(m.host_arch), target = MsvcArchName(r.arch);
    for (const auto& p : installations) {
        auto [data, err] = os::ReadFile(filepath::Join(p, "VC", "Auxiliary", "Build", "Microsoft.VCToolsVersion.default.txt").str());
        out += "default " + p + "\n" + (err ? std::string("-") : std::string(gopp::asStringView(data))) + "\n";
        MsvcInstallation i;
        i.path = p;
        if (auto v = toolsVersionOf(p)) i.tools_version = *v;
        else continue;
        for (const std::string& t : {target, host}) {
            if (t.empty() || host.empty()) continue;
            for (const char* program : {"cl.exe", "link.exe", "lib.exe"}) out += "tool " + fileIdStamp(filepath::Join(binDir(i, host, t), program).str());
            if (t == host) break;
        }
    }
    // The toolchain's own, which a definition's cl may take from another
    // MSVC version than the default (rule 5).
    for (const auto& p : {spec.cc, spec.link, spec.ar}) out += "toolchain " + fileIdStamp(p);
    // The Windows Kits' versions: an SDK added or removed.
    if (m.kits_root && !m.kits_root->empty()) {
        const std::string kits = filepath::FromOS(*m.kits_root).str();
        out += "kits " + dirStamp(filepath::Join(kits, "Include").str()) + "kits " + dirStamp(filepath::Join(kits, "Lib").str());
    }
    return out;
}

// The installations a kept discovery's stamps name; none if they aren't
// msvcStamps.
std::optional<std::vector<std::string>> keptInstallations(std::string_view kept) {
    if (!kept.starts_with(stampsHeader)) return std::nullopt;
    kept.remove_prefix(stampsHeader.size());
    std::vector<std::string> out;
    while (!kept.starts_with(installationsEnd)) {
        const std::size_t nl = kept.find('\n');
        if (nl == std::string_view::npos || !kept.starts_with("installation ")) return std::nullopt;
        out.emplace_back(kept.substr(13, nl - 13));
        kept.remove_prefix(nl + 1);
    }
    return out;
}

}  // namespace

#if !defined(_WIN32)
MsvcMachine ThisMachineMsvc() { return MsvcMachine{}; }
#endif

std::string VswherePath(const std::string& program_files_x86) {
    return filepath::Join(filepath::FromOS(program_files_x86).str(), "Microsoft Visual Studio", "Installer", "vswhere.exe").str();
}

const std::vector<std::string>& VswhereArgs() {
    static const std::vector<std::string> args{"-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-format", "json",
                                               "-utf8"};
    return args;
}

std::string MsvcArchName(std::string_view arch) {
    if (arch == "amd64") return "x64";
    if (arch == "386") return "x86";
    if (arch == "arm64") return "arm64";
    return {};
}

std::string MsvcArchOf(std::string_view msvc_name) {
    const std::string n = folded(msvc_name);
    if (n == "x64") return "amd64";
    if (n == "x86") return "386";
    if (n == "arm64") return "arm64";
    return {};
}

std::string MsvcTargetTriple(std::string_view arch) {
    if (arch == "amd64") return "x86_64-pc-windows-msvc";
    if (arch == "386") return "i686-pc-windows-msvc";
    if (arch == "arm64") return "aarch64-pc-windows-msvc";
    return {};
}

std::variant<std::vector<std::string>, std::string> ParseVswhere(std::string_view json) {
    gopp::json::Value v;
    if (auto err = gopp::json::Unmarshal(json, &v)) return std::format("vswhere.exe's output isn't JSON: {}", err->Error().str());
    if (!v.IsArray()) return std::string("vswhere.exe's output isn't a JSON list of installations");
    std::vector<std::string> out;
    for (const auto& i : v.AsArray()) {
        if (!i.IsObject() || !i["installationPath"].IsString()) continue;
        std::string p = i["installationPath"].AsString().str();
        std::replace(p.begin(), p.end(), '\\', '/');
        if (!p.empty()) out.push_back(p);
    }
    return out;
}

std::optional<std::string> ClVersionOf(std::string_view banner) {
    std::size_t k = 0;
    while (k < banner.size()) {
        while (k < banner.size() && std::isspace(static_cast<unsigned char>(banner[k]))) ++k;
        std::size_t end = k;
        while (end < banner.size() && !std::isspace(static_cast<unsigned char>(banner[end]))) ++end;
        if (std::string_view w = banner.substr(k, end - k); dotted(w)) return std::string(w);
        k = end;
    }
    return std::nullopt;
}

bool MsvcVersionLess(std::string_view a, std::string_view b) {
    auto numbers = [](std::string_view s) {
        std::vector<unsigned long long> out;
        std::size_t k = 0;
        while (k <= s.size()) {
            std::size_t dot = s.find('.', k);
            if (dot == std::string_view::npos) dot = s.size();
            unsigned long long n = 0;
            for (char c : s.substr(k, dot - k)) {
                if (std::isdigit(static_cast<unsigned char>(c))) n = n * 10 + static_cast<unsigned long long>(c - '0');
            }
            out.push_back(n);
            k = dot + 1;
        }
        return out;
    };
    auto x = numbers(a), y = numbers(b);
    const std::size_t n = std::max(x.size(), y.size());
    x.resize(n, 0);
    y.resize(n, 0);
    return x < y;
}

std::optional<std::string> NewestWindowsSdk(const std::string& kits_root) {
    const std::string include = filepath::Join(kits_root, "Include").str();
    auto [entries, err] = os::ReadDir(include);
    std::optional<std::string> newest;
    for (const auto& e : entries) {
        const std::string v = e->Name().str();
        if (!e->IsDir() || !dotted(v)) continue;
        if (!isFile(filepath::Join(include, v, "um", "windows.h").str())) continue;
        if (!newest || MsvcVersionLess(*newest, v)) newest = v;
    }
    return newest;
}

std::variant<std::vector<MsvcInstallation>, std::string> FindMsvcInstallations(const MsvcMachine& m, const std::string& target_arch) {
    auto paths = listInstallations(m);
    if (auto* e = std::get_if<std::string>(&paths)) return *e;
    const std::string host = MsvcArchName(m.host_arch), target = MsvcArchName(target_arch);
    auto found = withDefaultTools(m, std::get<std::vector<std::string>>(paths), host, target);
    if (found.empty()) {
        return std::format("{} lists no installation with the MSVC tools (Microsoft.VisualStudio.Component.VC.Tools.x86.x64) for Host{}{}",
                           VswherePath(m.program_files_x86), host.empty() ? m.host_arch : host, Provides);
    }
    return found;
}

namespace {

// DiscoverMsvc, setting listed to the installations vswhere.exe listed.
std::variant<ToolchainSpec, std::string> discoverMsvc(const MsvcMachine& m, const MsvcRequest& r, std::vector<std::string>& listed) {
    const std::string name = std::format("the msvc toolchain \"{}\"", r.toolchain);
    const std::string host = MsvcArchName(m.host_arch), target = MsvcArchName(r.arch);
    if (host.empty()) return std::format("{}: the MSVC tools don't run on this machine's architecture {}", name, m.host_arch);
    if (target.empty()) return std::format("{}: the MSVC tools don't build for the architecture {}", name, r.arch);
    auto paths = listInstallations(m);
    if (auto* e = std::get_if<std::string>(&paths)) return std::format("{}: {}", name, *e);
    listed = std::get<std::vector<std::string>>(paths);
    MsvcInstallation i;
    std::string where;
    if (!r.cl.empty()) {
        // The definition's cl: the installation that holds it, with the
        // tools of the MSVC version whose bin directory holds it (rule 5).
        auto of = std::find_if(listed.begin(), listed.end(), [&](const std::string& p) { return within(r.cl, p); });
        std::string all;  // each installation, for an error
        for (const auto& p : listed) all += (all.empty() ? "" : ", ") + p;
        if (of == listed.end()) {
            return std::format("{} names the cl {}, which isn't a cl.exe of an installation that vswhere.exe lists ({}){}", name, r.cl,
                               all.empty() ? std::string("none") : all, Provides);
        }
        auto version = toolsVersionOfCl(r.cl, *of);
        if (!version) {
            return std::format("{} names the cl {}, which isn't a cl.exe of the MSVC tools of the installation {} (VC\\Tools\\MSVC\\<version>\\bin){}",
                               name, r.cl, *of, Provides);
        }
        i.path = *of;
        i.tools_version = *version;
        where = std::format("the installation {} (MSVC tools {})", i.path, i.tools_version);
    } else {
        // The newest installation that matches the definition's version,
        // with its default MSVC version's tools (rules 2 and 5).
        auto all = withDefaultTools(m, listed, host, target);
        if (all.empty()) {
            return std::format("{}: {} lists no installation with the MSVC tools (Microsoft.VisualStudio.Component.VC.Tools.x86.x64) for Host{}{}", name,
                               VswherePath(m.program_files_x86), host, Provides);
        }
        const MsvcInstallation* chosen = nullptr;
        std::string found;  // each installation and its version, for an error
        for (const auto& c : all) found += std::format("{}{} is version {}", found.empty() ? "" : ", ", c.path, c.cl_version);
        for (const auto& c : all) {
            if (!dsl::ToolchainVersionMatches(r.version, c.cl_version)) continue;
            if (!chosen || MsvcVersionLess(chosen->cl_version, c.cl_version)) chosen = &c;
        }
        if (!chosen) {
            return std::format("{} is of version {}, but this machine has no msvc installation of that version: {}{}", name, r.version, found, Provides);
        }
        i = *chosen;
        where = std::format("the installation {} (version {})", i.path, i.cl_version);
    }
    ToolchainSpec spec;
    spec.kind = "msvc";
    spec.target = MsvcTargetTriple(r.arch);
    // Its tools for the configuration's architecture (rule 2).
    const std::string bin = binDir(i, host, target);
    const std::string hostBin = binDir(i, host, host);
    if (!isDir(bin)) {
        return std::format("{}: {} has no Host{}\\{} tools directory {}, which builds for {}{}", name, where, host, target, bin, r.arch, Provides);
    }
    for (auto [program, to] : {std::pair{"cl.exe", &spec.cc}, std::pair{"link.exe", &spec.link}, std::pair{"lib.exe", &spec.ar}}) {
        const std::string p = filepath::Join(bin, program).str();
        if (!isFile(p)) return std::format("{}: {} has no {}{}", name, where, p, Provides);
        *to = p;
    }
    // Its version: that of the cl.exe it runs (rule 5).
    if (i.cl != spec.cc) {
        auto version = clVersion(spec.cc, m);
        if (!version) return std::format("{}: {} doesn't report its version", name, spec.cc);
        i.cl_version = *version;
        if (!dsl::ToolchainVersionMatches(r.version, i.cl_version)) {
            return std::format("{} is of version {}, but its cl {} is version {}{}", name, r.version, spec.cc, i.cl_version, Provides);
        }
    }
    spec.version = i.cl_version;
    spec.cxx = spec.cc;
    spec.programs = {spec.cc, spec.link, spec.ar};
    for (const auto& d : filesEndingIn(bin, ".dll")) spec.programs.push_back(d);
    if (target != host) {
        for (const auto& d : filesEndingIn(hostBin, ".dll")) spec.programs.push_back(d);
    }
    const std::string include = filepath::Join(toolsDir(i), "include").str();
    const std::string lib = filepath::Join(toolsDir(i), "lib", target).str();
    for (const auto& d : {include, lib}) {
        if (!isDir(d)) return std::format("{}: {} has no directory {}{}", name, where, d, Provides);
    }
    spec.include_dirs.push_back(include);
    spec.library_dirs.push_back(lib);
    // The newest Windows SDK (rule 3).
    if (!m.kits_root || m.kits_root->empty()) {
        return std::format("{}: there is no Windows SDK: the registry key HKLM\\{} names no KitsRoot10{}", name, KitsRootsKey, Provides);
    }
    const std::string kits = filepath::FromOS(*m.kits_root).str();
    auto sdk = NewestWindowsSdk(kits);
    if (!sdk) return std::format("{}: there is no Windows SDK: {} has no version with um/windows.h{}", name, filepath::Join(kits, "Include").str(), Provides);
    for (const char* d : {"ucrt", "um", "shared", "winrt", "cppwinrt"}) {
        const std::string p = filepath::Join(kits, "Include", *sdk, d).str();
        if (isDir(p)) spec.include_dirs.push_back(p);
    }
    for (const char* d : {"ucrt", "um"}) {
        const std::string p = filepath::Join(kits, "Lib", *sdk, d, target).str();
        if (!isDir(p)) return std::format("{}: the Windows SDK {} has no directory {}{}", name, *sdk, p, Provides);
        spec.library_dirs.push_back(p);
    }
    // Its resource compiler (CXX-017), if it has one.
    if (const std::string rc = filepath::Join(kits, "bin", *sdk, host, "rc.exe").str(); isFile(rc)) {
        spec.programs.push_back(rc);
        spec.rc = rc;
    }
    return spec;
}

}  // namespace

std::variant<ToolchainSpec, std::string> DiscoverMsvc(const MsvcMachine& m, const MsvcRequest& r) {
    std::vector<std::string> listed;
    return discoverMsvc(m, r, listed);
}

std::variant<ToolchainSpec, std::string> CachedDiscoverMsvc(const MsvcMachine& m, const MsvcRequest& r, const std::string& dir, bool probe,
                                                            bool* discovered) {
    std::vector<std::string> listed;
    auto discover = [&] {
        if (discovered) *discovered = true;
        CountToolchainDiscovery();
        auto found = discoverMsvc(m, r, listed);
        // Stopped part of the way: nothing of it is kept.
        if (m.ctx && m.ctx->Err()) return std::variant<ToolchainSpec, std::string>(std::string("toolchain discovery was cancelled"));
        return found;
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return discover();
    // Rule 8's key, with IDENT-003 rule 2's.
    const std::string key = std::format("{}\nmsvc\narch {}\nversion {}\ncl {}\nhost {}\nprogram files {}\nprogram data {}\nkits {}\n", program, r.arch,
                                        r.version, r.cl, m.host_arch, m.program_files_x86, m.program_data,
                                        m.kits_root ? *m.kits_root : std::string("-")) +
                            DiscoveryEnvironmentKey(nullptr);
    return CachedToolchainSpec(
        dir, key, discover, [&](const ToolchainSpec& s) -> std::optional<std::string> { return msvcStamps(m, r, listed, s); }, probe,
        [&](const ToolchainSpec& s, const std::string& kept) {
            auto installations = keptInstallations(kept);
            return installations && msvcStamps(m, r, *installations, s) == kept;
        });
}

std::vector<std::string> MsvcInstallationCls(const MsvcMachine& m) {
    std::vector<std::string> out;
    auto listed = FindMsvcInstallations(m, m.host_arch);
    if (!std::holds_alternative<std::vector<MsvcInstallation>>(listed)) return out;
    const std::string host = MsvcArchName(m.host_arch);
    // The machine's own architecture first (rule 7).
    std::vector<std::string> targets{host};
    for (const char* t : {"x64", "x86", "arm64"}) {
        if (t != host) targets.push_back(t);
    }
    for (const auto& i : std::get<std::vector<MsvcInstallation>>(listed)) {
        for (const auto& t : targets) {
            const std::string bin = binDir(i, host, t);
            if (!isFile(filepath::Join(bin, "cl.exe").str()) || !isFile(filepath::Join(bin, "link.exe").str()) ||
                !isFile(filepath::Join(bin, "lib.exe").str())) {
                continue;
            }
            out.push_back(filepath::Join(bin, "cl.exe").str());
        }
    }
    return out;
}

}  // namespace jolt::ident
