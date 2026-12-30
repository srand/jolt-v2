#include "ident/fingerprint.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"

#include "ident/macho.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"

#include "files/sys.hpp"
#include "util/errors.hpp"
#include "util/files.hpp"

#include <gopp/runtime.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// b relative to a, or b if it is absolute: std::filesystem::path's /, which
// doesn't clean the result.
std::string under(const std::string& a, const std::string& b) {
    if (filepath::IsAbs(b) || a.empty()) return b;
    return a.ends_with('/') ? a + b : a + "/" + b;
}

// Absolute and lexically normal (std::filesystem::absolute, then
// lexically_normal).
std::string absolute(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    return err ? util::CleanKeepingSlash(p) : util::CleanKeepingSlash(p.ends_with('/') ? abs.str() + "/" : abs.str());
}

// What separates the directories of PATH and of a driver's
// -print-search-dirs: ':', and ';' on Windows, where a directory has a ':'.
constexpr char listSeparator = gopp::filepath::ListSeparator;

// The plugin gcc's linker loads for LTO, in its program directories.
#if defined(_WIN32)
constexpr const char* LtoPlugin = "liblto_plugin.dll";
#else
constexpr const char* LtoPlugin = "liblto_plugin.so";
#endif

// The program at path p, and on Windows, where a driver names a program
// without its extension, also at p.exe; nothing if neither is there.
std::optional<std::string> programAt(const std::string& p) {
    if (util::IsRegularFile(p)) return p;
#if defined(_WIN32)
    if (util::IsRegularFile(p + ".exe")) return p + ".exe";
#endif
    return std::nullopt;
}

// A modification time as std::filesystem::file_time_type counted it, which
// the kept signatures and stamps hold: nanoseconds since libstdc++'s file
// clock's epoch, 6437664000 s after the Unix epoch; the least for none.
constexpr std::int64_t fileClockEpochNs = 6437664000LL * 1000000000LL;
std::int64_t fileTimeCount(const os::FileInfo& fi) { return fi.ModTime().UnixNano() - fileClockEpochNs; }

// Paths in std::filesystem::path's order: element by element.
bool pathLess(std::string_view a, std::string_view b) {
    for (;;) {
        if (a.empty() || b.empty()) return a.empty() && !b.empty();
        const std::size_t i = a.find('/'), j = b.find('/');
        const std::string_view x = a.substr(0, i), y = b.substr(0, j);
        if (x != y) return x < y;
        a = i == std::string_view::npos ? std::string_view() : a.substr(i + 1);
        b = j == std::string_view::npos ? std::string_view() : b.substr(j + 1);
        if (a.empty() != b.empty()) return a.empty();
    }
}

}  // namespace

std::variant<FileId, std::string> IdentifyFile(const std::string& root, const std::string& rel, WorkspaceIndex* index) {
    const std::string p = under(root, rel);
    files::RecordFile(p);  // a workspace file jolt monitor watches (ENGINE-017)
    auto [st, err] = os::Lstat(p);
    if (err) return std::format("{}: no such file", rel);
    FileId id;
    id.path = rel;
    if (st->Mode() & os::ModeSymlink) {
        auto [target, lerr] = filepath::Readlink(p);
        if (lerr) return std::format("{}: can't read the symbolic link: {}", rel, util::ErrnoText(lerr));
        id.link_target = target.str();
        return id;
    }
    if (!st->Mode().IsRegular()) return std::format("{}: not a file", rel);
    auto h = index ? index->Hash(p) : HashFile(p);
    if (!h) return std::format("{}: can't read the file", rel);
    id.content = *h;
#if defined(_WIN32)
    id.executable = false;  // Windows has no executable bit (IDENT-001)
#else
    id.executable = (st->Mode() & 0100) != 0;
#endif
    return id;
}

void EncodeValue(Encoder& e, const dsl::Value& v) {
    using K = dsl::Value::Kind;
    switch (v.kind) {
    case K::string:
        e.String("string");
        e.List(v.segments.size());
        for (const auto& s : v.segments) {
            e.Int(static_cast<int>(s.kind));
            e.String(s.text);
            e.String(s.producer);
        }
        return;
    case K::boolean: e.String("bool"); e.Bool(v.b); return;
    case K::integer: e.String("int"); e.Int(v.i); return;
    case K::size: e.String("size"); e.Int(v.i); return;
    case K::duration: e.String("duration"); e.Int(v.i); return;
    case K::path: e.String("path"); e.String(v.text); e.String(v.producer); return;
    case K::placeholder: e.String("placeholder"); e.String(v.text); return;
    // A tool param's value (DSL-008); jobs get its program as a placeholder.
    case K::tool: e.String("tool"); e.Bool(v.b); e.String(v.text); e.String(v.producer); return;
    // A value of its own, distinct from "", [], {} and false (DSL-033).
    case K::none: e.String("none"); return;
    // A task reference (DSL-038), as its requires entry is written.
    case K::task: e.String("task"); e.String(v.String()); return;
    case K::list:
        e.String("list");
        e.List(v.items.size());
        for (const auto& item : v.items) EncodeValue(e, item);
        return;
    case K::map:
        e.String("map");
        e.List(v.entries.size());
        for (const auto& [k, item] : v.entries) {
            e.String(k);
            EncodeValue(e, item);
        }
        return;
    }
}

namespace {

void encodeFile(Encoder& e, const FileId& f) {
    e.String(f.path);
    if (f.link_target) {
        e.String("link");
        e.String(*f.link_target);
    } else if (f.directory) {
        e.String("directory");  // its path alone (CACHE-005)
    } else {
        e.String("file");
        e.Bytes(f.content);
        e.Bool(f.executable);
    }
}

// Every file below dir, identified relative to dir, sorted by path.
// Symbolic links are identified by their target and never followed.
std::variant<std::vector<FileId>, std::string> filesBelow(const std::string& dir) {
    std::vector<FileId> out;
    if (auto [fi, err] = os::Stat(dir); err || !fi->IsDir()) return out;  // a default include directory that doesn't exist counts as empty
    std::vector<std::string> todo{""};
    while (!todo.empty()) {
        std::string rel = todo.back();
        todo.pop_back();
        const std::string here = rel.empty() ? dir : under(dir, rel);
        auto [entries, lerr] = os::ReadDir(here);
        if (lerr) return std::format("{}: {}", here, util::ErrnoText(lerr));
        for (const auto& entry : entries) {
            std::string name = entry->Name().str();
            std::string child = rel.empty() ? name : rel + "/" + name;
            if (entry->IsDir()) {
                todo.push_back(child);
            } else {
                auto id = IdentifyFile(dir, child);
                if (auto* e = std::get_if<std::string>(&id)) return std::format("{}/{}", dir, *e);
                out.push_back(std::get<FileId>(id));
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const FileId& a, const FileId& b) { return a.path < b.path; });
    return out;
}

}  // namespace

std::variant<Digest, std::string> ToolchainIdentity(const ToolchainSpec& spec) {
    Hasher h;
    Encoder e(h);
    e.Field("toolchain");
    e.String(spec.kind);
    e.String(spec.version);
    e.List(spec.programs.size());
    for (const auto& p : spec.programs) {
        auto d = HashFile(p);
        if (!d) return std::format("{}: can't read the toolchain program", p);
        e.String(filepath::Base(p).str());
        e.Bytes(*d);
    }
    std::vector<std::string> dirs(spec.include_dirs.begin(), spec.include_dirs.end());
    if (spec.sysroot) dirs.push_back(*spec.sysroot);
    // An msvc toolchain's library directories, the files it links with
    // (CXX-009).
    if (spec.kind == "msvc") dirs.insert(dirs.end(), spec.library_dirs.begin(), spec.library_dirs.end());
    e.List(dirs.size());
    for (const auto& dir : dirs) {
        auto files = filesBelow(dir);
        if (auto* err = std::get_if<std::string>(&files)) return *err;
        const auto& list = std::get<std::vector<FileId>>(files);
        e.List(list.size());
        for (const auto& f : list) encodeFile(e, f);
    }
    e.List(spec.runtime_files.size());
    for (const auto& p : spec.runtime_files) {
        auto d = HashFile(p);
        if (!d) return std::format("{}: can't read the runtime file", p);
        e.String(filepath::Base(p).str());
        e.Bytes(*d);
    }
    return h.Final();
}

namespace {

// Every file a toolchain's identity covers, with its size and modification time.
std::string statSignature(const ToolchainSpec& spec) {
    std::string sig = spec.kind + "\n" + spec.version + "\n";
    // A file's size if it is a regular file, and its modification time,
    // following a link: one lstat, and a stat for a link.
    auto add = [&](const std::string& p) {
        std::uint64_t size = 0;
        std::int64_t mtime = std::numeric_limits<std::int64_t>::min();
        if (auto [st, err] = os::Lstat(p); !err) {
            if (st->Mode().IsRegular()) size = static_cast<std::uint64_t>(st->Size());
            if (!(st->Mode() & os::ModeSymlink)) mtime = fileTimeCount(*st);
            else if (auto [target, terr] = os::Stat(p); !terr) mtime = fileTimeCount(*target);
        }
        sig += std::format("{} {} {}\n", p, size, mtime);
    };
    for (const auto& p : spec.programs) add(p);
    for (const auto& p : spec.runtime_files) add(p);
    std::vector<std::string> dirs(spec.include_dirs.begin(), spec.include_dirs.end());
    if (spec.sysroot) dirs.push_back(*spec.sysroot);
    if (spec.kind == "msvc") dirs.insert(dirs.end(), spec.library_dirs.begin(), spec.library_dirs.end());
    for (const auto& d : dirs) {
        std::vector<std::string> todo{d};
        while (!todo.empty()) {
            std::string cur = todo.back();
            todo.pop_back();
            // In the directory's own order, as directory_iterator gave it,
            // which the signature keeps.
            auto [f, err] = os::Open(cur);
            if (err) break;
            auto [entries, rerr] = f->ReadDir(0);
            (void)f->Close();
            for (const auto& entry : entries) {
                const std::string at = under(cur, entry->Name().str());
                if (entry->IsDir()) todo.push_back(at);
                else add(at);
            }
            if (rerr) break;
        }
    }
    return sig;
}

}  // namespace

std::variant<Digest, std::string> CachedToolchainIdentity(const ToolchainSpec& spec, const std::string& dir) {
    std::string sig = statSignature(spec);
    const std::string file = filepath::Join(dir, "toolchains", Hex(HashBytes(sig))).str();
    if (auto [data, err] = os::ReadFile(file); !err) {
        std::istringstream f{std::string(gopp::asStringView(data))};
        std::string hex;
        f >> hex;
        if (hex.size() == 64) {
            Digest d;
            for (std::size_t k = 0; k < 32; ++k) d[k] = static_cast<std::uint8_t>(std::stoi(hex.substr(2 * k, 2), nullptr, 16));
            return d;
        }
    }
    auto id = ToolchainIdentity(spec);
    if (auto* d = std::get_if<Digest>(&id)) {
        (void)os::MkdirAll(filepath::Dir(file), 0777);
        (void)os::WriteFile(file, Hex(*d) + "\n", 0666);
    }
    return id;
}

namespace {

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    std::size_t k = s.find_first_not_of(' ');
    return k == std::string::npos ? std::string() : s.substr(k);
}

}  // namespace

// Where a program is: as given if it contains a directory, otherwise found
// on PATH. Symbolic links are kept, so that the sandbox can have the
// program under the name its callers use (SANDBOX-001).
std::optional<std::string> resolveProgram(const std::string& prog, const EnvOverlay* env = nullptr) {
    if (prog.find('/') != std::string::npos) {
        auto found = programAt(prog);
        if (!found) return std::nullopt;
        return absolute(*found);
    }
    std::string p;
    bool given = false;
    if (env) {
        for (const auto& [k, v] : *env) {
            if (k == "PATH") p = v, given = true;
        }
    }
    if (!given) {
        auto [path, ok] = os::LookupEnv("PATH");
        if (!ok) return std::nullopt;
        p = path.str();
    }
    auto found = FindOnPath(prog, p);
    if (!found) return std::nullopt;
    return absolute(*found);
}

namespace {

// The option with which the linker names each file it reads. Apple's ld
// has GNU ld's short one only.
#if defined(__APPLE__)
constexpr const char* LinkTrace = "-Wl,-t";
#else
constexpr const char* LinkTrace = "-Wl,--trace";
#endif

// The files a compile and link of a small program use, as the driver's and
// collect2's -v output and the linker's --trace name them: the programs it
// runs (the first word of each command line they print), and the runtime
// files, linker scripts and libraries it reads, those a linker script names
// included, which --trace names too, each alone on its line.
struct TrialLink {
    std::vector<std::string> programs;
    std::vector<std::string> files;
    bool libcxx = false;  // the C++ driver linked with -stdlib=libc++
};

// The temporary directory, as std::filesystem::temp_directory_path found
// it: $TMPDIR, $TMP, $TEMP or $TEMPDIR, else /tmp.
std::string tempDirectory() {
    for (const char* name : {"TMPDIR", "TMP", "TEMP", "TEMPDIR"}) {
        if (auto v = os::Getenv(name); !v.empty()) return v.str();
    }
    return "/tmp";
}

// The C++ and the C driver each link with their own runtime files: an
// executable, a shared library and a static executable, which fails, adding
// nothing, where the toolchain can't link statically (no libc.a). With
// libcxx, the C++ driver also links with -stdlib=libc++ a program that
// includes a header of libc++, which tells whether libc++ works with it
// (SANDBOX-001 rule 3).
TrialLink trialLink(const std::string& cxx, const std::string& cc, const EnvOverlay& env, bool libcxx) {
    static std::atomic<unsigned> counter{0};  // several discoveries may run at once
    const std::string dir = filepath::Join(tempDirectory(), std::format("jolt-toolchain-{}-{}", os::Getpid(), counter++)).str();
    (void)os::RemoveAll(dir);
    (void)os::MkdirAll(dir, 0777);
    (void)os::WriteFile(dir + "/t.cpp", "int main() { return 0; }\n", 0666);
    (void)os::WriteFile(dir + "/t.c", "int main(void) { return 0; }\n", 0666);
    (void)os::WriteFile(dir + "/tlibcxx.cpp", "#include <cstddef>\nint main() { return 0; }\n", 0666);
    TrialLink out;
    auto add = [](std::vector<std::string>& to, const std::string& p) {
        if (std::find(to.begin(), to.end(), p) == to.end()) to.push_back(p);
    };
    OutputOptions inDir;
    inDir.dir = dir;
    inDir.env = env;
    inDir.env.emplace_back("TMPDIR", dir);
    std::vector<std::vector<std::string>> links;
    for (const auto& [driver, src] : {std::pair{cxx, "t.cpp"}, std::pair{cc, "t.c"}}) {
        // Each its own output, as they run at once.
        std::string out = std::string(src) == "t.c" ? "c" : "cpp";
        links.push_back({driver, "-v", "-Wl,-v", LinkTrace, src, "-o", "t-" + out});
        links.push_back({driver, "-v", "-Wl,-v", LinkTrace, "-shared", "-fPIC", src, "-o", "t-" + out + ".so"});
        links.push_back({driver, "-v", "-Wl,-v", LinkTrace, "-static", src, "-o", "t-" + out + "-static"});
    }
    const std::size_t libcxxLink = links.size();
    if (libcxx) links.push_back({cxx, "-v", "-Wl,-v", LinkTrace, "-stdlib=libc++", "tlibcxx.cpp", "-o", "t-libcxx"});
    // The links run at once; their output is read in this order, so the
    // result doesn't depend on which finishes first.
    std::vector<std::optional<std::string>> texts(links.size());
    {
        gopp::sync::WaitGroup wg;
        for (std::size_t k = 0; k < links.size(); ++k) {
            wg.Add(1);
            gopp::go([&, k] {
                texts[k] = Output(links[k], inDir);
                wg.Done();
            });
        }
        wg.Wait();
    }
    out.libcxx = libcxx && texts[libcxxLink].has_value();
    for (const auto& text : texts) {
        if (!text) continue;
        for (std::size_t k = 0; k < text->size();) {
            std::size_t nl = text->find('\n', k);
            if (nl == std::string::npos) nl = text->size();
            const std::string line = text->substr(k, nl - k);
            k = nl + 1;
            std::vector<std::string> toks;
            for (std::size_t a = 0; a < line.size();) {
                std::size_t end = line.find_first_of(" \t\r", a);
                if (end == std::string::npos) end = line.size();
                if (end > a) toks.push_back(line.substr(a, end - a));
                a = end + 1;
            }
            for (std::size_t t = 0; t < toks.size(); ++t) {
                std::string tok = toks[t];
                while (!tok.empty() && (tok.front() == '(' || tok.front() == '"' || tok.front() == '\'')) tok.erase(0, 1);
                while (!tok.empty() && (tok.back() == ')' || tok.back() == '"' || tok.back() == '\'' || tok.back() == ':')) tok.pop_back();
#if defined(_WIN32)
                tok = filepath::FromOS(tok).str();
                if (!filepath::IsAbs(tok)) continue;
                if (auto found = programAt(tok)) tok = *found;
#else
                if (!tok.starts_with('/')) continue;
#endif
                const std::string p = util::CleanKeepingSlash(tok);
                if (p == dir || p.starts_with(dir + "/")) continue;  // its own temporary files
                if (!util::IsRegularFile(p)) continue;
                // A program is the first word of a command line; a line of
                // one path alone is a file the linker's --trace names, a
                // runtime file, whose directory isn't one of the toolchain's
                // programs (SANDBOX-001 rule 9).
                add(t == 0 && toks.size() > 1 ? out.programs : out.files, p);
            }
        }
    }
    (void)os::RemoveAll(dir);
    return out;
}

// The include directories of a driver's -E -v output, between "#include
// <...> search starts here:" and "End of search list.", resolved.
std::vector<std::string> includeDirs(const std::string& v) {
    std::vector<std::string> out;
    bool in = false;
    std::size_t k = 0;
    while (k < v.size()) {
        std::size_t nl = v.find('\n', k);
        std::string line = v.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? v.size() : nl + 1;
        if (line.starts_with("#include <...> search starts here:")) {
            in = true;
        } else if (line.starts_with("End of search list.")) {
            in = false;
        } else if (in) {
            std::string dir = trim(line);
            if (dir.ends_with(" (framework directory)")) dir = dir.substr(0, dir.size() - 22);
            out.push_back(util::WeaklyCanonical(dir));
        }
    }
    return out;
}

}  // namespace

std::optional<std::string> FindLibraryFile(const ToolchainSpec& spec, const std::string& name) {
    for (const auto& d : spec.library_dirs) {
        const std::string p = under(d, name);
        if (util::IsRegularFile(p)) return util::CleanKeepingSlash(p);
    }
    return std::nullopt;
}

std::string SdkOf(const ToolchainSpec& spec) {
    if (!spec.sdkroot.empty()) return spec.sdkroot;
    for (const auto* list : {&spec.include_dirs, &spec.c_include_dirs}) {
        for (const auto& d : *list) {
            if (std::string sdk = SdkOf(d); !sdk.empty()) return sdk;
        }
    }
    return {};
}

std::vector<const char*> LibraryEndings(const ToolchainSpec& spec) {
    if (spec.target.find("apple") != std::string::npos || spec.target.find("darwin") != std::string::npos) return {".tbd", ".dylib", ".a"};
    return {".so", ".a"};
}

std::optional<std::string> FindSystemLibrary(const ToolchainSpec& spec, const std::string& name) {
    const auto endings = LibraryEndings(spec);
    if (endings.size() == 2) {
        for (const char* ending : endings) {
            if (auto p = FindLibraryFile(spec, "lib" + name + ending)) return p;
        }
        return std::nullopt;
    }
    std::vector<std::string> dirs = spec.library_dirs;
    if (const std::string sdk = SdkOf(spec); !sdk.empty()) dirs.push_back(under(sdk, "usr/lib"));
    for (const auto& d : dirs) {
        for (const char* ending : endings) {
            const std::string p = under(d, "lib" + name + ending);
            if (util::IsRegularFile(p)) return util::CleanKeepingSlash(p);
        }
    }
    return std::nullopt;
}

namespace {

std::atomic<std::uint64_t> discoveries{0};

// Drivers of which one or both are Apple's stand-ins, as the tools they
// run, and what these run with (DSL-015 rule 9).
struct AppleDrivers {
    std::string cxx, cc, sdk;
    EnvOverlay env;
};

// None if neither driver is a stand-in, or isn't found.
std::variant<std::optional<AppleDrivers>, std::string> behindStandIns(const std::string& cxx, const std::string& cc, const EnvOverlay* env) {
    AppleDrivers d{cxx, cc, {}, env ? *env : EnvOverlay{}};
#if defined(__APPLE__)
    bool any = false;
    for (std::string* driver : {&d.cxx, &d.cc}) {
        if (driver->empty()) continue;
        auto at = resolveProgram(*driver, env);
        if (!at) continue;
        auto tool = BehindStandIn(*at);
        if (tool.index() == 1) return std::get<1>(tool);
        if (std::get<0>(tool) == *at) continue;
        *driver = std::get<0>(tool);
        any = true;
    }
    if (any) {
        OutputOptions quiet;
        quiet.with_stderr = false;
        auto out = Output({"/usr/bin/xcrun", "--show-sdk-path"}, quiet);
        d.sdk = out ? trim(*out) : std::string();
        if (!util::IsDirectory(d.sdk)) return std::format("{}: xcrun finds no macOS SDK, which it needs", d.cxx);
        std::erase_if(d.env, [](const auto& kv) { return kv.first == "SDKROOT"; });
        d.env.emplace_back("SDKROOT", d.sdk);
        return std::optional<AppleDrivers>(std::move(d));
    }
#endif
    return std::optional<AppleDrivers>();
}

#if defined(__APPLE__)
// The selected Xcode's tool of that name.
std::optional<std::string> appleTool(const std::string& name) {
    const std::string standIn = "/usr/bin/" + name;
    auto tool = BehindStandIn(standIn);
    if (tool.index() == 1 || std::get<0>(tool) == standIn) return std::nullopt;
    return std::get<0>(tool);
}
#endif

// The toolchain of drivers found through a stand-in: its SDK, whose
// version they read from a file (IDENT-001 rule 9).
std::variant<ToolchainSpec, std::string> withSdk(std::variant<ToolchainSpec, std::string> found, const std::string& sdk) {
    if (auto* s = std::get_if<ToolchainSpec>(&found)) {
        s->sdkroot = sdk;
        if (std::string f = under(sdk, "SDKSettings.json"); util::IsRegularFile(f)) s->runtime_files.push_back(std::move(f));
    }
    return found;
}

}  // namespace

std::uint64_t ToolchainDiscoveries() { return discoveries.load(); }

void CountToolchainDiscovery() { ++discoveries; }

std::variant<ToolchainSpec, std::string> DiscoverGnuToolchain(const std::string& kind, const std::string& driver, const EnvOverlay* env,
                                                              const std::string& cc_driver, gopp::ptr<gopp::context::Context> ctx) {
    auto apple = behindStandIns(driver, cc_driver, env);
    if (auto* e = std::get_if<std::string>(&apple)) return *e;
    if (const auto& a = std::get<0>(apple)) return withSdk(DiscoverGnuToolchain(kind, a->cxx, &a->env, a->cc, ctx), a->sdk);
    const std::string null(CompilerNull);
    // The driver runs with env's variables, and programs are found on its
    // PATH, if it is given (CXX-005, DIST-005).
    OutputOptions with;
    if (env) with.env = *env;
    with.ctx = ctx;
    // Killed with what it started when ctx is done (ENGINE-003 rule 14).
    with.own_group = ctx != nullptr;
    auto resolved = resolveProgram(driver, env);
    if (!resolved) return std::format("{}: the compiler isn't found", driver);
    const std::string cxx = *resolved;
    ++discoveries;
    ToolchainSpec spec;
    spec.kind = kind;
    auto version = Output({cxx, kind == "gcc" ? "-dumpfullversion" : "-dumpversion"}, with);
    if (!version) return std::format("{}: can't ask the compiler for its version", cxx);
    spec.version = trim(*version);
    auto addProgram = [&](const std::string& p) {
        if (std::find(spec.programs.begin(), spec.programs.end(), p) == spec.programs.end()) spec.programs.push_back(p);
    };
    addProgram(cxx);
    spec.cxx = cxx;
    // The C driver beside it: gcc for g++, clang for clang++ (CXX-004).
    std::string name = filepath::Base(cxx).str();
    for (auto [from, to] : {std::pair{"clang++", "clang"}, std::pair{"g++", "gcc"}}) {
        if (auto at = name.find(from); at != std::string::npos) {
            name.replace(at, std::strlen(from), to);
            break;
        }
    }
    // Or the C driver a toolchain definition names (DSL-023).
    auto cc = resolveProgram(cc_driver.empty() ? under(filepath::Dir(cxx).str(), name) : cc_driver, env);
    if (!cc && !cc_driver.empty()) return std::format("{}: the C compiler isn't found", cc_driver);
    if (!cc) return std::format("{}: the C compiler {} isn't beside it", cxx, name);
    spec.cc = *cc;
    addProgram(spec.cc);
    // clang's dependency scanner beside it, for C++20 modules (CXX-006):
    // clang-scan-deps for clang++, clang-scan-deps-21 for clang++-21.
    if (kind == "clang") {
        std::string scanner = filepath::Base(cxx).str();
        if (auto at = scanner.find("clang++"); at != std::string::npos) {
            scanner.replace(at, 7, "clang-scan-deps");
            if (auto p = resolveProgram(under(filepath::Dir(cxx).str(), scanner), env)) {
                spec.scan_deps = *p;
                addProgram(*p);
            }
        }
    }
    // A toolchain outside the Nix store finds the programs its drivers run
    // by name, as and ld, and its archiver ar, in its program directories
    // and its drivers' directories, by the path each is named or found by
    // and the one it resolves to, never on the client's PATH (IDENT-001
    // rule 9): a Nix shell's ld is a wrapper script that the toolchain's
    // jobs can't run.
    // A Nix toolchain finds them on the PATH its driver is found on
    // (CXX-005, DIST-005).
    // A driver named outside the store that resolves into it, such as a
    // link to a Nix shell's ccache masquerade, is a Nix toolchain's too.
    const bool nixToolchain = util::CleanKeepingSlash(cxx).starts_with("/nix/store/") || util::WeaklyCanonical(cxx).starts_with("/nix/store/");
    std::vector<std::string> driverDirs;
    for (const auto& d : {cxx, spec.cc}) {
        for (const auto& dir : {filepath::Dir(d).str(), filepath::Dir(util::WeaklyCanonical(d)).str()}) {
            if (std::find(driverDirs.begin(), driverDirs.end(), dir) == driverDirs.end()) driverDirs.push_back(dir);
        }
    }
    // Its search directories, in one call rather than one -print-prog-name
    // or -print-file-name per file: Jolt searches them as the driver does.
    auto dirs = Output({cxx, "-print-search-dirs"}, with);
    if (!dirs) return std::format("{}: can't ask the compiler for its search directories", cxx);
    for (std::size_t k = 0; k < dirs->size();) {
        std::size_t nl = dirs->find('\n', k);
        std::string line = dirs->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? dirs->size() : nl + 1;
        std::vector<std::string>* to = nullptr;
        std::string rest;
        if (line.starts_with("programs: ")) to = &spec.program_dirs, rest = line.substr(10);
        if (line.starts_with("libraries: ")) to = &spec.library_dirs, rest = line.substr(11);
        if (!to) continue;
        if (rest.starts_with("=")) rest.erase(0, 1);
        for (std::size_t a = 0; a <= rest.size();) {
            std::size_t c = rest.find(listSeparator, a);
            if (c == std::string::npos) c = rest.size();
            if (c > a) to->push_back(rest.substr(a, c - a));
            a = c + 1;
        }
    }
    auto v = Output({cxx, "-E", "-v", "-x", "c++", null, "-o", null}, with);
    if (!v) return std::format("{}: can't ask the compiler for its include directories", cxx);
    for (std::size_t k = 0; k < v->size();) {
        std::size_t nl = v->find('\n', k);
        std::string line = v->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? v->size() : nl + 1;
        if (line.starts_with("Target: ")) spec.target = trim(line.substr(8));
    }
    // The first executable file of that name in dirs.
    auto findIn = [](const std::vector<std::string>& dirs, const std::string& prog) -> std::optional<std::string> {
        for (const auto& d : dirs) {
            const std::string p = under(d, prog);
#if defined(_WIN32)
            if (auto found = programAt(p)) return util::CleanKeepingSlash(*found);  // Windows has no execute permission to check
#else
            if (util::IsRegularFile(p) && !gopp::unix::Access(p, gopp::unix::X_OK_)) return util::CleanKeepingSlash(p);
#endif
        }
        return std::nullopt;
    };
    // Where a program the drivers run by name is found besides the program
    // directories: the drivers' directories, or for a Nix toolchain PATH.
    auto byName = [&](const std::string& prog) { return nixToolchain ? resolveProgram(prog, env) : findIn(driverDirs, prog); };
    // -print-prog-name: its program directories, then <target>-<prog> and
    // <prog> where the driver runs a program it doesn't find there from.
    std::vector<const char*> progs = {"as", "ld"};
    if (kind == "gcc") progs = {"cc1", "cc1plus", "lto1", "collect2", "as", "ld", "lto-wrapper", LtoPlugin};
    [[maybe_unused]] std::string appleDir;  // of those Xcode has for it
    auto lookUp = [&](const std::string& prog) {
        std::optional<std::string> found = findIn(spec.program_dirs, prog);
        if (!found && !spec.target.empty()) found = byName(spec.target + "-" + prog);
        if (!found) found = byName(prog);
#if defined(__APPLE__)
        // Homebrew's GCC has none of these: Xcode's (IDENT-001 rule 9).
        if (!found && !nixToolchain && (prog == "as" || prog == "ld" || prog == "ar")) {
            if (found = appleTool(prog); found) appleDir = filepath::Dir(*found).str();
        }
#endif
        return found;
    };
    for (const char* prog : progs) {
        if (auto found = lookUp(prog)) addProgram(*found);
    }
    // The archiver that cxx.archive runs and the rules pass to a build
    // system (CXX-004): for a toolchain outside the store, found as as and
    // ld are, never on the client's PATH, whose ar in a Nix shell is Nix's
    // (IDENT-001 rule 9); for a Nix toolchain, ar on its driver's PATH.
    auto ar = nixToolchain ? resolveProgram("ar", env) : lookUp("ar");
    if (!ar && nixToolchain) return std::string("the archiver ar isn't found on PATH");
    if (!ar) {
        std::string where;
        for (const auto* list : {&spec.program_dirs, &driverDirs}) {
            for (const auto& d : *list) where += (where.empty() ? "" : ", ") + d;
        }
        return std::format("{}: the archiver {}ar isn't found in the toolchain's program directories or its drivers' directories ({})", cxx,
                           spec.target.empty() ? "" : spec.target + "-ar or ", where);
    }
    spec.ar = *ar;
    addProgram(spec.ar);
    // The archiver that knows its LTO objects, for cxx.archive with
    // cxx.lto (CXX-013 rule 3): gcc-ar beside gcc (gcc-ar-13 for g++-13,
    // <target>-gcc-ar for <target>-g++), llvm-ar beside clang
    // (llvm-ar-21 for clang++-21), found as ar is; among programs if it is
    // there.
    {
        std::string lto = filepath::Base(cxx).str();
        for (auto [from, to] : {std::pair{"clang++", "llvm-ar"}, std::pair{"g++", "gcc-ar"}}) {
            if (auto at = lto.find(from); at != std::string::npos) {
                lto.replace(at, std::strlen(from), to);
                break;
            }
        }
        if (lto != filepath::Base(cxx).str()) {
            std::optional<std::string> found = nixToolchain ? resolveProgram(lto, env) : findIn(driverDirs, lto);
            if (!found && !nixToolchain) found = lookUp(lto);
            if (found) {
                spec.lto_ar = *found;
                addProgram(spec.lto_ar);
            }
        }
    }
    // The programs that split a program's debug information (CXX-015,
    // IDENT-001 rule 9): gcc's objcopy, clang's llvm-objcopy (llvm-objcopy-21
    // for clang++-21), and for a clang that targets macOS its dsymutil and
    // strip, found as ar is, also with the target as a prefix; among
    // programs if they are there. A toolchain without them is an error
    // only for a task that splits (CXX-015 rule 9).
    {
        auto find = [&](const std::string& prog) { return nixToolchain ? resolveProgram(prog, env) : lookUp(prog); };
        std::vector<std::string> objcopies;
        if (kind == "clang") {
            std::string named = filepath::Base(cxx).str();
            if (auto at = named.find("clang++"); at != std::string::npos) {
                named.replace(at, 7, "llvm-objcopy");
                if (named != "llvm-objcopy") objcopies.push_back(named);
            }
            objcopies.push_back("llvm-objcopy");
        } else {
            objcopies.push_back("objcopy");
        }
        for (const auto& name : objcopies) {
            if (auto found = find(name)) {
                spec.objcopy = *found;
                addProgram(spec.objcopy);
                break;
            }
        }
        if (kind == "clang" && (spec.target.find("apple") != std::string::npos || spec.target.find("darwin") != std::string::npos)) {
            for (auto [name, to] : {std::pair{"dsymutil", &spec.dsymutil}, std::pair{"strip", &spec.strip}}) {
                if (auto found = find(name)) {
                    *to = *found;
                    addProgram(*to);
                }
            }
        }
    }
    // The resource compiler of a toolchain that targets Windows (CXX-017
    // rule 10, IDENT-001 rule 9): gcc's windres, also with the target as
    // a prefix (x86_64-w64-mingw32-windres), clang's llvm-rc (llvm-rc-21
    // for clang++-21), found as ar is; among programs if it is there. A
    // toolchain without one is an error only for a task that needs it.
    if (spec.target.find("mingw") != std::string::npos || spec.target.find("windows") != std::string::npos ||
        spec.target.find("cygwin") != std::string::npos) {
        std::vector<std::string> names;
        if (kind == "clang") {
            std::string named = filepath::Base(cxx).str();
            if (auto at = named.find("clang++"); at != std::string::npos) {
                named.replace(at, 7, "llvm-rc");
                if (named != "llvm-rc") names.push_back(named);
            }
            names.push_back("llvm-rc");
        } else {
            if (!spec.target.empty()) names.push_back(spec.target + "-windres");
            names.push_back("windres");
        }
        for (const auto& name : names) {
            std::optional<std::string> found = nixToolchain ? resolveProgram(name, env) : lookUp(name);
            if (found) {
                spec.rc = *found;
                addProgram(spec.rc);
                break;
            }
        }
    }
    // The driver may run the assembler, and collect2 the linker, by their
    // plain names, whatever -print-prog-name reports: from PATH, which for
    // a toolchain outside the store is its program and drivers' directories,
    // any of which the job's PATH may find them in first.
    for (const char* prog : {"as", "ld"}) {
        if (nixToolchain) {
            if (auto path = resolveProgram(prog, env)) addProgram(*path);
            continue;
        }
        for (const auto& d : driverDirs) {
            if (auto path = findIn({d}, prog)) addProgram(*path);
        }
    }
#if defined(__APPLE__)
    // Apple's as is a script, and what it runs assembles too.
    for (std::size_t k = 0; k < spec.programs.size(); ++k) {
        if (filepath::Base(spec.programs[k]) != "as") continue;
        for (const auto& p : AppleAssemblerPrograms(spec.programs[k])) {
            if (util::IsRegularFile(p)) addProgram(p);
        }
    }
    // Apple's ar runs the ranlib beside it, a link to libtool, to write an
    // archive's index (IDENT-001 rule 9).
    if (auto [real, err] = filepath::EvalSymlinks(spec.ar); !err) {
        if (const std::string ranlib = under(filepath::Dir(real).str(), "ranlib"); util::IsRegularFile(ranlib)) addProgram(ranlib);
    }
#endif
#if defined(_WIN32)
    // The DLLs those programs load that aren't Windows' own, such as MinGW's
    // libwinpthread-1.dll, which are the toolchain's (IDENT-001 rule 9), as
    // Windows finds them: in the program's directory, then on the job's
    // PATH, the toolchain's directories. So are those of the C and C++
    // runtime that the drivers link programs with.
    auto dllOf = [&](const std::string& name, const std::string& dir) -> std::optional<std::string> {
        std::vector<std::string> in = {dir};
        in.insert(in.end(), spec.program_dirs.begin(), spec.program_dirs.end());
        in.insert(in.end(), driverDirs.begin(), driverDirs.end());
        for (const auto& d : in) {
            if (const std::string p = under(d, name); util::IsRegularFile(p)) return util::CleanKeepingSlash(p);
        }
        return std::nullopt;
    };
    for (const char* dll : {"libstdc++-6.dll", "libgcc_s_seh-1.dll", "libgcc_s_dw2-1.dll", "libc++.dll", "libunwind.dll"}) {
        if (auto found = dllOf(dll, driverDirs.front())) addProgram(*found);
    }
    // The list grows by what the DLLs import in turn.
    for (std::size_t k = 0; k < spec.programs.size(); ++k) {
        const std::string from = spec.programs[k];
        for (const auto& dll : ImportedDlls(from)) {
            if (auto found = dllOf(dll, filepath::Dir(from).str())) addProgram(*found);
        }
    }
#endif
    // The environment the drivers link the trial programs in: for a
    // toolchain outside the store, with its program and drivers'
    // directories as PATH, as the job's PATH has them (SANDBOX-001 rule 9).
    EnvOverlay linkEnv;
    if (env) linkEnv = *env;
    if (!nixToolchain) {
        std::string path;
        for (const auto* dirs : {&spec.program_dirs, &driverDirs}) {
            for (const auto& d : *dirs) {
                if (auto [fi, err] = os::Stat(d); err || !fi->IsDir()) continue;
                path += (path.empty() ? "" : std::string(1, listSeparator)) + util::CleanKeepingSlash(d);
            }
        }
#if defined(__APPLE__)
        if (!appleDir.empty()) path += ":" + appleDir;
        path += ":/bin:/usr/bin";  // for the script that is Apple's as
#endif
        std::erase_if(linkEnv, [](const auto& kv) { return kv.first == "PATH"; });
        linkEnv.emplace_back("PATH", path);
    }
    spec.include_dirs = includeDirs(*v);
    // The C driver's, asked for separately: a C compile's differ from a
    // C++ compile's (IDE-002 rule 7).
    auto cv = Output({spec.cc, "-E", "-v", "-x", "c", null, "-o", null}, with);
    if (!cv) return std::format("{}: can't ask the C compiler for its include directories", spec.cc);
    spec.c_include_dirs = includeDirs(*cv);
    // The runtime files, under the names the driver and the linker use.
    std::vector<std::string> runtime;
    // The C library's own libraries (glibc's libpthread, libdl and librt are
    // part of libc) are C runtime files too, and the static C library and
    // the start file of -static-pie (SANDBOX-001 rule 3).
    for (const char* rt : {"libstdc++.so", "libc++.so", "libc.so", "libc.a", "libm.so", "crt1.o", "rcrt1.o", "crti.o", "crtn.o", "libgcc.a", "libgcc_s.so",
                           "libpthread.so", "libpthread.a", "libdl.so", "libdl.a", "librt.so", "librt.a", "libm.a", "libutil.so",
                           "libutil.a", "libresolv.so", "libresolv.a", "libatomic.so", "libatomic.a",
                           // The static C++ and gcc runtimes, for -static-libstdc++ and -static-libgcc.
                           "libstdc++.a", "libsupc++.a", "libgcc_eh.a"}) {
        if (auto path = FindLibraryFile(spec, rt)) runtime.push_back(*path);
    }
    // On macOS, the names of the C library that a link gives without
    // declaring them (SANDBOX-001 rule 3).
    if (LibraryEndings(spec).size() > 2) {
        for (const char* name : {"c", "m", "pthread", "dl", "util", "resolv"}) {
            if (auto path = FindSystemLibrary(spec, name)) runtime.push_back(*path);
        }
    }
    TrialLink trial = trialLink(cxx, spec.cc, linkEnv, kind == "clang");
    for (const auto& p : trial.programs) addProgram(p);
    for (const auto& p : trial.files) runtime.push_back(p);
    // With -stdlib=libc++, clang's include directories for libc++, which a
    // job of the toolchain reads whatever -stdlib it uses (SANDBOX-001 rule 3).
    if (trial.libcxx) {
        OutputOptions linking;
        linking.env = linkEnv;
        if (auto lv = Output({cxx, "-stdlib=libc++", "-E", "-v", "-x", "c++", null, "-o", null}, linking)) {
            for (const auto& dir : includeDirs(*lv)) {
                if (std::find(spec.include_dirs.begin(), spec.include_dirs.end(), dir) == spec.include_dirs.end()) spec.include_dirs.push_back(dir);
            }
        }
    }
    // In std::filesystem::path's order, which the identity keeps.
    std::sort(runtime.begin(), runtime.end(), pathLess);
    runtime.erase(std::unique(runtime.begin(), runtime.end()), runtime.end());
    for (const auto& p : runtime) {
        if (std::find(spec.programs.begin(), spec.programs.end(), p) == spec.programs.end()) spec.runtime_files.push_back(p);
    }
    return spec;
}

std::string ProgramStamp() {
    // Read once, under sync::Once rather than in a static's initializer:
    // the file calls park.
    static gopp::sync::Once once;
    static std::string stamp;
    once.Do([] {
        auto [self, err] = files::SelfExecutable();
        if (err) return;
        auto [fi, serr] = os::Stat(self);
        if (serr) return;
        stamp = std::format("{} {} {}", self.view(), fi->Size(), fileTimeCount(*fi));
    });
    return stamp;
}

bool WriteCacheFile(const std::string& file, std::string_view content) {
    (void)os::MkdirAll(filepath::Dir(file), 0777);
    static std::atomic<unsigned> serial{0};
    const std::string tmp = file + std::format(".tmp-{}-{}", os::Getpid(), serial++);
    if (os::WriteFile(tmp, content, 0666)) {
        (void)os::Remove(tmp);
        return false;
    }
    if (os::Rename(tmp, file)) {
        (void)os::Remove(tmp);
        return false;
    }
    return true;
}

namespace {

bool inStore(const std::string& p) { return util::CleanKeepingSlash(p).starts_with("/nix/store/"); }

// Whether the variable of this process's environment may change what a
// driver, its wrapper or the linker reports.
bool driverVariable(std::string_view name) {
    static const std::set<std::string, std::less<>> names = {
        "PATH", "LANG", "LANGUAGE", "COMPILER_PATH", "LIBRARY_PATH", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH", "OBJCPLUS_INCLUDE_PATH", "DEPENDENCIES_OUTPUT", "SUNPRO_DEPENDENCIES", "SOURCE_DATE_EPOCH", "SDKROOT",
        "MACOSX_DEPLOYMENT_TARGET", "TMPDIR"};
    if (names.contains(name)) return true;
    for (std::string_view prefix : {"NIX_", "GCC_", "LC_", "LD_", "CCC_", "CLANG_", "COLLECT_", "DYLD_"}) {
        if (name.starts_with(prefix)) return true;
    }
    return false;
}

// The records of a kept spec: tag and value pairs, each ended by a NUL,
// the first naming its key by its hash.
// Version 2 has the C include directories (c_include): a kept spec of
// version 1 doesn't decode, and the toolchain is discovered again.
// Version 3 has the LTO archiver (lto_ar, CXX-013).
// Version 4 has the programs that split debug information (objcopy,
// dsymutil and strip, CXX-015).
// Version 5 has the resource compiler (rc, CXX-017).
// Version 6 has an installed msvc's link.exe (link, CXX-009 rule 8).
constexpr std::string_view specHeader = "jolt toolchain spec 6";

std::string encodeSpec(const std::string& key, const ToolchainSpec& s, const std::optional<std::string>& stamps) {
    std::string out;
    auto put = [&](std::string_view tag, std::string_view value) {
        out += tag;
        out += '\0';
        out += value;
        out += '\0';
    };
    put(specHeader, Hex(HashBytes(key)));  // the key itself may hold NULs
    put("kind", s.kind);
    put("version", s.version);
    for (const auto& p : s.programs) put("program", p);
    for (const auto& p : s.include_dirs) put("include", p);
    for (const auto& p : s.c_include_dirs) put("c_include", p);
    if (s.sysroot) put("sysroot", *s.sysroot);
    for (const auto& p : s.runtime_files) put("runtime", p);
    put("cc", s.cc);
    put("cxx", s.cxx);
    put("ar", s.ar);
    for (const auto& p : s.program_dirs) put("program_dir", p);
    for (const auto& p : s.library_dirs) put("library_dir", p);
    put("target", s.target);
    put("scan_deps", s.scan_deps);
    put("lto_ar", s.lto_ar);
    put("objcopy", s.objcopy);
    put("dsymutil", s.dsymutil);
    put("strip", s.strip);
    put("rc", s.rc);
    put("link", s.link);
    // What it is compared with before it is used: none for a toolchain
    // whose files all lie in /nix/store (IDENT-003 rules 3 and 4).
    if (stamps) put("stamps", *stamps);
    put("end", "");
    return out;
}

std::optional<ToolchainSpec> decodeSpec(const std::string& key, std::string_view text, std::optional<std::string>& stamps) {
    stamps.reset();
    std::vector<std::string_view> fields;
    for (std::size_t k = 0; k < text.size();) {
        std::size_t end = text.find('\0', k);
        if (end == std::string_view::npos) return std::nullopt;  // cut short
        fields.push_back(text.substr(k, end - k));
        k = end + 1;
    }
    if (fields.size() < 4 || fields.size() % 2 != 0) return std::nullopt;
    if (fields[0] != specHeader || fields[1] != Hex(HashBytes(key))) return std::nullopt;
    if (fields[fields.size() - 2] != "end") return std::nullopt;
    ToolchainSpec s;
    for (std::size_t k = 2; k + 2 < fields.size(); k += 2) {
        std::string_view tag = fields[k];
        std::string v(fields[k + 1]);
        if (tag == "kind") s.kind = v;
        else if (tag == "version") s.version = v;
        else if (tag == "program") s.programs.emplace_back(v);
        else if (tag == "include") s.include_dirs.emplace_back(v);
        else if (tag == "c_include") s.c_include_dirs.emplace_back(v);
        else if (tag == "sysroot") s.sysroot = v;
        else if (tag == "runtime") s.runtime_files.emplace_back(v);
        else if (tag == "cc") s.cc = v;
        else if (tag == "cxx") s.cxx = v;
        else if (tag == "ar") s.ar = v;
        else if (tag == "program_dir") s.program_dirs.emplace_back(v);
        else if (tag == "library_dir") s.library_dirs.emplace_back(v);
        else if (tag == "target") s.target = v;
        else if (tag == "scan_deps") s.scan_deps = v;
        else if (tag == "lto_ar") s.lto_ar = v;
        else if (tag == "objcopy") s.objcopy = v;
        else if (tag == "dsymutil") s.dsymutil = v;
        else if (tag == "strip") s.strip = v;
        else if (tag == "rc") s.rc = v;
        else if (tag == "link") s.link = v;
        else if (tag == "stamps") stamps = v;
        else return std::nullopt;
    }
    if (s.kind.empty() || s.cxx.empty()) return std::nullopt;
    return s;
}

}  // namespace

bool StoreOnlyToolchainSpec(const ToolchainSpec& s) {
    auto ok = [](const std::string& p) { return inStore(p) && !os::Stat(p).second; };
    std::vector<const std::vector<std::string>*> lists = {&s.programs, &s.include_dirs, &s.c_include_dirs, &s.runtime_files};
    for (const auto* list : lists) {
        for (const auto& p : *list) {
            if (!ok(p)) return false;
        }
    }
    for (const auto& p : {s.cc, s.cxx, s.ar}) {
        if (!ok(p)) return false;
    }
    if (s.sysroot && !ok(*s.sysroot)) return false;
    if (!s.scan_deps.empty() && !ok(s.scan_deps)) return false;
    if (!s.lto_ar.empty() && !ok(s.lto_ar)) return false;
    for (const auto& p : {s.objcopy, s.dsymutil, s.strip, s.rc}) {
        if (!p.empty() && !ok(p)) return false;
    }
    // The directories it searches: a file that appears in one outside the
    // store could change what discovery finds. They needn't exist.
    for (const auto* list : {&s.program_dirs, &s.library_dirs}) {
        for (const auto& p : *list) {
            if (!inStore(p)) return false;
        }
    }
    return true;
}

std::string DiscoveryEnvironmentKey(const EnvOverlay* env, const std::function<bool(std::string_view)>& also) {
    std::map<std::string, std::string> vars;  // the variables the drivers run with, of those that count
    for (const auto& e : os::Environ()) {
        std::string_view kv = e.view();
        auto eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view name = kv.substr(0, eq);
        if (!driverVariable(name) && !(also && also(name))) continue;
        vars[std::string(name)] = std::string(kv.substr(eq + 1));
    }
    std::string key;
    if (env) {
        for (const auto& [k, v] : *env) vars.erase(k);
        // As given, in order: the drivers run with exactly these.
        key += "env\n";
        for (const auto& [k, v] : *env) key += k + "=" + v + '\0';
    }
    key += "process\n";
    for (const auto& [k, v] : vars) key += k + "=" + v + '\0';
    return key;
}

std::string DiscoveryPath(const EnvOverlay* env) {
    if (env) {
        for (const auto& [k, v] : *env) {
            if (k == "PATH") return v;
        }
    }
    return os::Getenv("PATH").str();
}

bool PathInStore(const std::string& path) {
    for (std::size_t k = 0; k <= path.size();) {
        std::size_t colon = path.find(listSeparator, k);
        if (colon == std::string::npos) colon = path.size();
        if (colon > k && !inStore(path.substr(k, colon - k))) return false;
        k = colon + 1;
    }
    return true;
}

std::string DiscoveryFileStamp(const std::string& path) {
    // The file at path, a link not followed, and what it resolves to.
    auto stampOf = [](const std::string& p, bool follow) {
        files::Stat_t st;
        if (follow ? files::Stat(p, &st) : files::Lstat(p, &st)) return std::string("-");
        return std::format("{} {} {} {}", st.Ino, st.Size, files::ModTimeNs(st), st.Mode);
    };
    return std::format("{}\n {}\n {}\n {}\n", path, stampOf(path, false), util::WeaklyCanonical(path), stampOf(path, true));
}

std::optional<std::string> ToolchainSpecKey(const std::string& kind, const std::string& cxx_driver, const EnvOverlay* env, const std::string& cc_driver) {
    std::string stamp = ProgramStamp();
    if (stamp.empty()) return std::nullopt;
    return std::format("{}\n{}\n{}\n{}\n", stamp, kind, cxx_driver, cc_driver) + DiscoveryEnvironmentKey(env);
}

std::optional<std::string> ToolchainStamps(const ToolchainSpec& spec, const std::string& cxx_driver, const std::string& cc_driver, const EnvOverlay* env) {
    const std::string path = DiscoveryPath(env);
    // Rule 3: drivers given by a path in the store, or by name on a PATH
    // all in the store, and every file the discovery found in the store.
    bool store = PathInStore(path) && StoreOnlyToolchainSpec(spec);
    for (const auto& d : {cxx_driver, cc_driver}) {
        if (d.find('/') != std::string::npos && !inStore(absolute(d))) store = false;
    }
    if (store) return std::nullopt;
    // Rule 4: where each driver as named resolves, and what it is; the as,
    // ld and ar it runs, among the programs it runs, and what each is; the
    // directories in which discovery searched for them.
    std::string out;
    std::vector<std::string> drivers = {cxx_driver, cc_driver.empty() ? spec.cc : cc_driver};
    for (const auto& d : drivers) {
        auto r = resolveProgram(d, env);
        out += "driver " + d + "\n" + (r ? DiscoveryFileStamp(*r) : std::string("-\n"));
    }
    std::vector<std::string> programs = spec.programs;
    for (const auto& p : {spec.cc, spec.cxx, spec.ar}) {
        if (std::find(programs.begin(), programs.end(), p) == programs.end()) programs.push_back(p);
    }
    for (const auto& p : programs) out += "program " + DiscoveryFileStamp(p);
    std::vector<std::string> dirs = spec.program_dirs;
    for (const auto& d : {spec.cxx, spec.cc}) {
        dirs.push_back(filepath::Dir(d).str());
        dirs.push_back(filepath::Dir(util::WeaklyCanonical(d)).str());
    }
    // A Nix toolchain finds them on its PATH (CXX-005).
    if (inStore(spec.cxx) || util::WeaklyCanonical(spec.cxx).starts_with("/nix/store/")) {
        for (std::size_t k = 0; k <= path.size();) {
            std::size_t colon = path.find(listSeparator, k);
            if (colon == std::string::npos) colon = path.size();
            if (colon > k) dirs.push_back(path.substr(k, colon - k));
            k = colon + 1;
        }
    }
    std::set<std::string> seen;
    for (const auto& d : dirs) {
        if (!seen.insert(d).second) continue;
        files::Stat_t st;
        out += "dir " + d + " " + (files::Stat(d, &st) ? std::string("-") : std::format("{} {}", st.Ino, files::ModTimeNs(st))) + "\n";
    }
    return out;
}

std::variant<ToolchainSpec, std::string> CachedToolchainSpec(const std::string& dir, const std::string& key,
                                                             const std::function<std::variant<ToolchainSpec, std::string>()>& discover,
                                                             const std::function<std::optional<std::string>(const ToolchainSpec&)>& stamps, bool probe,
                                                             const std::function<bool(const ToolchainSpec&, const std::string&)>& still) {
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    // --probe-toolchains discovers again whatever is kept (IDENT-003 rule 6).
    if (!probe) {
        if (auto [data, err] = os::ReadFile(file); !err) {
            std::string text(gopp::asStringView(data));
            std::optional<std::string> kept;
            if (auto s = decodeSpec(key, text, kept)) {
                // A store toolchain's while its store paths exist (IDENT-003
                // rule 3); any other's while it is as it was (rule 4).
                if (!kept && StoreOnlyToolchainSpec(*s)) return *s;
                if (kept && still && still(*s, *kept)) return *s;
                if (kept && !still && stamps && stamps(*s) == kept) return *s;
            }
        }
    }
    auto found = discover();
    if (auto* s = std::get_if<ToolchainSpec>(&found)) {
        std::optional<std::string> st = stamps ? stamps(*s) : std::nullopt;
        if (st || StoreOnlyToolchainSpec(*s)) WriteCacheFile(file, encodeSpec(key, *s, st));
    }
    return found;
}

std::variant<ToolchainSpec, std::string> CachedDiscoverGnuToolchain(const std::string& kind, const std::string& cxx_driver, const EnvOverlay* env,
                                                                    const std::string& cc_driver, const std::string& dir, bool probe,
                                                                    bool* discovered, gopp::ptr<gopp::context::Context> ctx) {
    // Found again each time, so that another Xcode, or an update of it, is
    // another toolchain (DSL-015 rule 9).
    auto apple = behindStandIns(cxx_driver, cc_driver, env);
    if (auto* e = std::get_if<std::string>(&apple)) return *e;
    if (const auto& a = std::get<0>(apple)) return withSdk(CachedDiscoverGnuToolchain(kind, a->cxx, &a->env, a->cc, dir, probe, discovered, ctx), a->sdk);
    auto discover = [&] {
        if (discovered) *discovered = true;
        auto found = DiscoverGnuToolchain(kind, cxx_driver, env, cc_driver, ctx);
        // Stopped part of the way: nothing of it is kept.
        if (ctx && ctx->Err()) return std::variant<ToolchainSpec, std::string>(std::string("toolchain discovery was cancelled"));
        return found;
    };
    auto key = dir.empty() ? std::nullopt : ToolchainSpecKey(kind, cxx_driver, env, cc_driver);
    if (!key) return discover();
#if defined(__APPLE__)
    // Its as, ld and ar may be the selected Xcode's.
    *key += "xcode\n" + appleTool("ar").value_or("-") + "\n";
#endif
    return CachedToolchainSpec(dir, *key, discover, [&](const ToolchainSpec& s) { return ToolchainStamps(s, cxx_driver, cc_driver, env); }, probe);
}

Digest Fingerprint(const JobInfluences& j) {
    Hasher h;
    Encoder e(h);
    e.Field("jolt-fingerprint");
    e.Int(j.format_version);
    e.Field("kind");
    e.String(j.kind);
    e.Field("task");
    e.String(j.task);
    e.Field("params");
    e.List(j.params.size());
    for (const auto& [k, v] : j.params) {
        e.String(k);
        EncodeValue(e, v);
    }
    e.Field("config");
    auto reads = j.config_reads;
    std::sort(reads.begin(), reads.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    e.List(reads.size());
    for (const auto& [k, v] : reads) {
        e.String(k);
        EncodeValue(e, v);
    }
    e.Field("target");
    e.String(j.target_os);
    e.String(j.target_arch);
    e.Field("toolchain");
    e.Bytes(j.toolchain);
    e.Field("inputs");
    auto inputs = j.inputs;
    std::sort(inputs.begin(), inputs.end(), [](const FileId& a, const FileId& b) { return a.path < b.path; });
    e.List(inputs.size());
    for (const auto& f : inputs) encodeFile(e, f);
    e.Field("generated");
    auto gen = j.generated;
    std::sort(gen.begin(), gen.end(), [](const GeneratedInput& a, const GeneratedInput& b) {
        return std::pair(Hex(a.producer), a.path) < std::pair(Hex(b.producer), b.path);
    });
    e.List(gen.size());
    for (const auto& g : gen) {
        e.Bytes(g.producer);
        e.String(g.path);
    }
    e.Field("run");
    e.List(j.run.size());
    for (const auto& arg : j.run) {
        e.List(arg.size());
        for (const auto& p : arg) {
            e.Int(static_cast<int>(p.kind));
            e.String(p.text);
            if (p.kind == ArgPart::Kind::generated) e.Bytes(p.producer);
        }
    }
    e.Field("outputs");
    e.List(j.outputs.size());
    for (const auto& o : j.outputs) e.String(o);
    e.Field("env");
    auto env = j.env;
    std::sort(env.begin(), env.end());
    e.List(env.size());
    for (const auto& [k, v] : env) {
        e.String(k);
        e.String(v);
    }
    e.Field("hosts");
    auto hosts = j.hosts;
    std::sort(hosts.begin(), hosts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    e.List(hosts.size());
    for (const auto& [k, d] : hosts) {
        e.String(k);
        e.Bytes(d);
    }
    // Only jobs with identities inside a Nix environment have this field,
    // so that the fingerprints of the others stay as they were (DIST-005).
    if (!j.store_hosts.empty()) {
        e.Field("store-hosts");
        auto stored = j.store_hosts;
        std::sort(stored.begin(), stored.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        e.List(stored.size());
        for (const auto& [k, f] : stored) {
            e.String(k);
            e.String(f.store_path);
            e.String(f.path);
        }
    }
    // Only jobs that run tools have this field, so that the fingerprints of
    // the others stay as they were.
    if (!j.tools.empty()) {
        e.Field("tools");
        auto tools = j.tools;
        std::sort(tools.begin(), tools.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        e.List(tools.size());
        for (auto& t : tools) {
            e.String(t.name);
            e.String(t.program);
            std::sort(t.programs.begin(), t.programs.end());
            e.List(t.programs.size());
            for (const auto& [k, v] : t.programs) {
                e.String(k);
                e.String(v);
            }
            std::sort(t.generated.begin(), t.generated.end(), [](const GeneratedInput& a, const GeneratedInput& b) {
                return std::pair(Hex(a.producer), a.path) < std::pair(Hex(b.producer), b.path);
            });
            e.List(t.generated.size());
            for (const auto& g : t.generated) {
                e.Bytes(g.producer);
                e.String(g.path);
            }
            std::sort(t.files.begin(), t.files.end(), [](const FileId& a, const FileId& b) { return a.path < b.path; });
            e.List(t.files.size());
            for (const auto& f : t.files) encodeFile(e, f);
        }
    }
    // Only compiles have this field (IDENT-002).
    if (j.encoded_candidate_headers && (!j.sorted_candidate_headers || !j.sorted_candidate_headers->empty())) {
        e.Field("candidate_headers");
        e.Encoded(*j.encoded_candidate_headers);
    } else if (j.sorted_candidate_headers && !j.sorted_candidate_headers->empty()) {
        e.Field("candidate_headers");
        e.List(j.sorted_candidate_headers->size());
        for (const auto& p : *j.sorted_candidate_headers) e.String(p);
    } else if (!j.candidate_headers.empty()) {
        e.Field("candidate_headers");
        auto hs = j.candidate_headers;
        std::sort(hs.begin(), hs.end());
        e.List(hs.size());
        for (const auto& p : hs) e.String(p);
    }
    // Only jobs with capabilities have this field, so that the fingerprints
    // of the others stay as they were (SANDBOX-004).
    if (!j.caps.empty()) {
        e.Field("caps");
        auto caps = j.caps;
        std::sort(caps.begin(), caps.end());
        e.List(caps.size());
        for (const auto& c : caps) e.String(c);
    }
    // Only jobs of a configuration with a root have this field, so that
    // the fingerprints of the others stay as they were (SANDBOX-008).
    if (!j.root.empty()) {
        e.Field("root");
        e.String(j.root);
    }
    // Only salted builds and forced jobs have these (ENGINE-008, ENGINE-007).
    if (!j.salt.empty()) {
        e.Field("salt");
        e.String(j.salt);
    }
    if (!j.taint.empty()) {
        e.Field("taint");
        e.String(j.taint);
    }
    return h.Final();
}

namespace {

// An influence as DiffInfluences compares it: its text for people, and a
// key that differs whenever its encoding does.
struct Shown {
    std::string text, key;
};

std::string valueKey(const dsl::Value& v) {
    Hasher h;
    Encoder e(h);
    EncodeValue(e, v);
    return Hex(h.Final());
}

std::string fileText(const FileId& f) {
    if (f.link_target) return "-> " + *f.link_target;
    if (f.directory) return "directory";
    return Hex(f.content) + (f.executable ? " executable" : "");
}

std::string argText(const Arg& arg) {
    std::string s;
    for (const auto& p : arg) {
        switch (p.kind) {
        case ArgPart::Kind::text: s += p.text; break;
        case ArgPart::Kind::placeholder: s += "${" + p.text + "}"; break;
        case ArgPart::Kind::path: s += p.text; break;
        case ArgPart::Kind::generated: s += p.text + " (from " + Hex(p.producer) + ")"; break;
        }
    }
    return s;
}

std::string argKey(const Arg& arg) {
    Hasher h;
    Encoder e(h);
    e.List(arg.size());
    for (const auto& p : arg) {
        e.Int(static_cast<int>(p.kind));
        e.String(p.text);
        if (p.kind == ArgPart::Kind::generated) e.Bytes(p.producer);
    }
    return Hex(h.Final());
}

// Every influence of j by name, as Fingerprint covers it.
std::map<std::string, Shown> shown(const JobInfluences& j) {
    std::map<std::string, Shown> m;
    auto plain = [&](const std::string& name, const std::string& text) { m[name] = Shown{text, text}; };
    plain("format version", std::to_string(j.format_version));
    plain("kind", j.kind);
    plain("task", j.task);
    std::string order;
    for (const auto& [k, v] : j.params) {
        m["param " + k] = Shown{v.String(), valueKey(v)};
        order += (order.empty() ? "" : ", ") + k;
    }
    plain("param order", order);  // params are in declaration order
    for (const auto& [k, v] : j.config_reads) m["config " + k] = Shown{v.String(), valueKey(v)};
    plain("target", j.target_os + "/" + j.target_arch);
    plain("toolchain", Hex(j.toolchain));
    for (const auto& f : j.inputs) plain("input " + f.path, fileText(f));
    for (const auto& g : j.generated) plain("generated " + g.path + " from " + Hex(g.producer), "yes");
    for (std::size_t k = 0; k < j.run.size(); ++k) m["argument " + std::to_string(k + 1)] = Shown{argText(j.run[k]), argKey(j.run[k])};
    for (std::size_t k = 0; k < j.outputs.size(); ++k) plain("output " + std::to_string(k + 1), j.outputs[k]);
    for (const auto& [k, v] : j.env) plain("env " + k, v);
    for (const auto& [k, d] : j.hosts) plain("host " + k, Hex(d));
    for (const auto& [k, f] : j.store_hosts) plain("host " + k, "/nix/store/" + f.store_path + "/" + f.path);
    for (const auto& t : j.tools) {
        const std::string p = "tool " + t.name;
        plain(p, "yes");
        plain(p + " program", t.program);
        for (const auto& [k, v] : t.programs) plain(p + " program " + k, v);
        for (const auto& g : t.generated) plain(p + " generated " + g.path + " from " + Hex(g.producer), "yes");
        for (const auto& f : t.files) plain(p + " file " + f.path, fileText(f));
    }
    for (const auto& h : j.candidate_headers) plain("candidate " + h, "yes");
    for (const auto& c : j.caps) plain("capability " + c, "yes");
    if (!j.root.empty()) plain("root", j.root);
    if (!j.salt.empty()) plain("salt", j.salt);
    if (!j.taint.empty()) plain("taint", j.taint);
    return m;
}

}  // namespace

std::vector<InfluenceDifference> DiffInfluences(const JobInfluences& a, const JobInfluences& b) {
    auto ma = shown(a), mb = shown(b);
    std::vector<InfluenceDifference> out;
    const std::string none = "(none)";
    auto ia = ma.begin(), ib = mb.begin();
    while (ia != ma.end() || ib != mb.end()) {
        if (ib == mb.end() || (ia != ma.end() && ia->first < ib->first)) {
            out.push_back({ia->first, ia->second.text, none});
            ++ia;
        } else if (ia == ma.end() || ib->first < ia->first) {
            out.push_back({ib->first, none, ib->second.text});
            ++ib;
        } else {
            if (ia->second.key != ib->second.key) out.push_back({ia->first, ia->second.text, ib->second.text});
            ++ia;
            ++ib;
        }
    }
    return out;
}

Digest CompileFingerprint(const Digest& base, std::vector<ReadHeader> read) {
    std::sort(read.begin(), read.end(), [](const ReadHeader& a, const ReadHeader& b) { return a.path < b.path; });
    Hasher h;
    Encoder e(h);
    e.Field("jolt-compile");
    e.Bytes(base);
    e.List(read.size());
    for (const auto& r : read) {
        e.String(r.path);
        e.Bytes(r.hash);
    }
    return h.Final();
}

}  // namespace jolt::ident
