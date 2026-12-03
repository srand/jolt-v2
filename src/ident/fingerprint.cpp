#include "ident/fingerprint.hpp"

#include "ident/run.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <thread>

#include <unistd.h>

extern char** environ;

namespace jolt::ident {

namespace fs = std::filesystem;

std::variant<FileId, std::string> IdentifyFile(const std::string& root, const std::string& rel, WorkspaceIndex* index) {
    std::error_code ec;
    fs::path p = fs::path(root) / rel;
    fs::file_status st = fs::symlink_status(p, ec);
    if (ec || !fs::exists(st)) return std::format("{}: no such file", rel);
    FileId id;
    id.path = rel;
    if (fs::is_symlink(st)) {
        id.link_target = fs::read_symlink(p, ec).generic_string();
        if (ec) return std::format("{}: can't read the symbolic link: {}", rel, ec.message());
        return id;
    }
    if (!fs::is_regular_file(st)) return std::format("{}: not a file", rel);
    auto h = index ? index->Hash(p) : HashFile(p);
    if (!h) return std::format("{}: can't read the file", rel);
    id.content = *h;
#if defined(_WIN32)
    id.executable = false;  // Windows has no executable bit (IDENT-001)
#else
    id.executable = (st.permissions() & fs::perms::owner_exec) != fs::perms::none;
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
std::variant<std::vector<FileId>, std::string> filesBelow(const fs::path& dir) {
    std::vector<FileId> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;  // a default include directory that doesn't exist counts as empty
    std::vector<std::string> todo{""};
    while (!todo.empty()) {
        std::string rel = todo.back();
        todo.pop_back();
        fs::path here = rel.empty() ? dir : dir / rel;
        std::error_code lec;
        fs::directory_iterator it(here, lec);
        if (lec) return std::format("{}: {}", here.string(), lec.message());
        for (fs::directory_iterator end; it != end;) {
            std::string name = it->path().filename().string();
            std::string child = rel.empty() ? name : rel + "/" + name;
            std::error_code sec;
            fs::file_status st = fs::symlink_status(it->path(), sec);
            if (sec) return std::format("{}: {}", it->path().string(), sec.message());
            if (st.type() == fs::file_type::directory) {
                todo.push_back(child);
            } else {
                auto id = IdentifyFile(dir, child);
                if (auto* e = std::get_if<std::string>(&id)) return std::format("{}/{}", dir.string(), *e);
                out.push_back(std::get<FileId>(id));
            }
            std::error_code iec;
            it.increment(iec);
            if (iec) return std::format("{}: {}", here.string(), iec.message());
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
        e.String(fs::path(p).filename().string());
        e.Bytes(*d);
    }
    std::vector<fs::path> dirs(spec.include_dirs.begin(), spec.include_dirs.end());
    if (spec.sysroot) dirs.push_back(*spec.sysroot);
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
        e.String(fs::path(p).filename().string());
        e.Bytes(*d);
    }
    return h.Final();
}

namespace {

// Every file a toolchain's identity covers, with its size and modification time.
std::string statSignature(const ToolchainSpec& spec) {
    std::string sig = spec.kind + "\n" + spec.version + "\n";
    auto add = [&](const fs::path& p) {
        std::error_code ec;
        auto st = fs::symlink_status(p, ec);
        auto size = fs::is_regular_file(st) ? fs::file_size(p, ec) : 0;
        auto mtime = fs::last_write_time(p, ec).time_since_epoch().count();
        sig += std::format("{} {} {}\n", p.string(), size, mtime);
    };
    for (const auto& p : spec.programs) add(p);
    for (const auto& p : spec.runtime_files) add(p);
    std::vector<fs::path> dirs(spec.include_dirs.begin(), spec.include_dirs.end());
    if (spec.sysroot) dirs.push_back(*spec.sysroot);
    for (const auto& d : dirs) {
        std::error_code ec;
        std::vector<fs::path> todo{d};
        while (!todo.empty()) {
            fs::path cur = todo.back();
            todo.pop_back();
            for (fs::directory_iterator it(cur, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code sec;
                auto st = fs::symlink_status(it->path(), sec);
                if (st.type() == fs::file_type::directory) todo.push_back(it->path());
                else add(it->path());
            }
        }
    }
    return sig;
}

}  // namespace

std::variant<Digest, std::string> CachedToolchainIdentity(const ToolchainSpec& spec, const std::string& dir) {
    std::string sig = statSignature(spec);
    fs::path file = fs::path(dir) / "toolchains" / Hex(HashBytes(sig));
    std::error_code ec;
    if (std::ifstream f(file); f) {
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
        fs::create_directories(file.parent_path(), ec);
        std::ofstream(file) << Hex(*d) << "\n";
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
std::optional<fs::path> resolveProgram(const fs::path& prog, const EnvOverlay* env = nullptr) {
    std::error_code ec;
    if (prog.has_parent_path()) {
        if (!fs::is_regular_file(prog, ec)) return std::nullopt;
        return fs::absolute(prog, ec).lexically_normal();
    }
    std::string p;
    bool given = false;
    if (env) {
        for (const auto& [k, v] : *env) {
            if (k == "PATH") p = v, given = true;
        }
    }
    if (!given) {
        const char* path = std::getenv("PATH");
        if (!path) return std::nullopt;
        p = path;
    }
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t colon = p.find(':', k);
        if (colon == std::string::npos) colon = p.size();
        fs::path cand = fs::path(p.substr(k, colon - k)) / prog;
        if (colon > k && fs::is_regular_file(cand, ec)) return fs::absolute(cand, ec).lexically_normal();
        k = colon + 1;
    }
    return std::nullopt;
}

namespace {

// The files a compile and link of a small program use, as the driver's and
// collect2's -v output and the linker's --trace name them: the programs it
// runs (the first word of each command line they print), and the runtime
// files, linker scripts and libraries it reads.
struct TrialLink {
    std::vector<fs::path> programs;
    std::vector<fs::path> files;
};

// The C++ and the C driver each link with their own runtime files.
TrialLink trialLink(const fs::path& cxx, const fs::path& cc, const EnvOverlay* env) {
    std::error_code ec;
    static std::atomic<unsigned> counter{0};  // several discoveries may run at once
    fs::path dir = fs::temp_directory_path(ec) / std::format("jolt-toolchain-{}-{}", ::getpid(), counter++);
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::ofstream(dir / "t.cpp") << "int main() { return 0; }\n";
    std::ofstream(dir / "t.c") << "int main(void) { return 0; }\n";
    TrialLink out;
    auto add = [](std::vector<fs::path>& to, const fs::path& p) {
        if (std::find(to.begin(), to.end(), p) == to.end()) to.push_back(p);
    };
    OutputOptions inDir;
    inDir.dir = dir;
    if (env) inDir.env = *env;
    inDir.env.emplace_back("TMPDIR", dir.string());
    std::vector<std::vector<std::string>> links;
    for (const auto& [driver, src] : {std::pair{cxx, "t.cpp"}, std::pair{cc, "t.c"}}) {
        // Each its own output, as they run at once.
        std::string out = std::string(src) == "t.c" ? "c" : "cpp";
        links.push_back({driver.string(), "-v", "-Wl,-v", "-Wl,--trace", src, "-o", "t-" + out});
        links.push_back({driver.string(), "-v", "-Wl,-v", "-Wl,--trace", "-shared", "-fPIC", src, "-o", "t-" + out + ".so"});
    }
    // The links run at once; their output is read in this order, so the
    // result doesn't depend on which finishes first.
    std::vector<std::optional<std::string>> texts(links.size());
    {
        std::vector<std::thread> threads;
        for (std::size_t k = 0; k < links.size(); ++k) threads.emplace_back([&, k] { texts[k] = Output(links[k], inDir); });
        for (auto& t : threads) t.join();
    }
    for (const auto& text : texts) {
        if (!text) continue;
        bool lineStart = true;
        std::size_t k = 0;
        while (k < text->size()) {
            std::size_t end = text->find_first_of(" \t\n\r", k);
            if (end == std::string::npos) end = text->size();
            std::string tok = text->substr(k, end - k);
            bool first = lineStart && !tok.empty();
            if (!tok.empty()) lineStart = false;
            if (end < text->size() && (*text)[end] == '\n') lineStart = true;
            k = end + 1;
            while (!tok.empty() && (tok.front() == '(' || tok.front() == '"' || tok.front() == '\'')) tok.erase(0, 1);
            while (!tok.empty() && (tok.back() == ')' || tok.back() == '"' || tok.back() == '\'' || tok.back() == ':')) tok.pop_back();
            if (!tok.starts_with('/')) continue;
            fs::path p = fs::path(tok).lexically_normal();
            auto [a, b] = std::mismatch(dir.begin(), dir.end(), p.begin(), p.end());
            if (a == dir.end()) continue;  // its own temporary files
            if (!fs::is_regular_file(p, ec)) continue;
            add(first ? out.programs : out.files, p);
        }
    }
    fs::remove_all(dir, ec);
    return out;
}

}  // namespace

std::optional<std::string> FindLibraryFile(const ToolchainSpec& spec, const std::string& name) {
    for (const auto& d : spec.library_dirs) {
        std::error_code ec;
        fs::path p = fs::path(d) / name;
        if (fs::is_regular_file(p, ec)) return p.lexically_normal();
    }
    return std::nullopt;
}

std::variant<ToolchainSpec, std::string> DiscoverGnuToolchain(const std::string& kind, const std::string& driver, const EnvOverlay* env,
                                                              const std::string& cc_driver) {
    // The driver runs with env's variables, and programs are found on its
    // PATH, if it is given (CXX-005, DIST-005).
    OutputOptions with;
    if (env) with.env = *env;
    auto resolved = resolveProgram(driver, env);
    if (!resolved) return std::format("{}: the compiler isn't found", driver);
    const fs::path cxx = *resolved;
    ToolchainSpec spec;
    spec.kind = kind;
    auto version = Output({cxx.string(), kind == "gcc" ? "-dumpfullversion" : "-dumpversion"}, with);
    if (!version) return std::format("{}: can't ask the compiler for its version", cxx.string());
    spec.version = trim(*version);
    auto addProgram = [&](const fs::path& p) {
        if (std::find(spec.programs.begin(), spec.programs.end(), p) == spec.programs.end()) spec.programs.push_back(p);
    };
    addProgram(cxx);
    spec.cxx = cxx;
    // The C driver beside it: gcc for g++, clang for clang++ (CXX-004).
    std::string name = cxx.filename().string();
    for (auto [from, to] : {std::pair{"clang++", "clang"}, std::pair{"g++", "gcc"}}) {
        if (auto at = name.find(from); at != std::string::npos) {
            name.replace(at, std::strlen(from), to);
            break;
        }
    }
    // Or the C driver a toolchain definition names (DSL-023).
    auto cc = resolveProgram(cc_driver.empty() ? cxx.parent_path() / name : fs::path(cc_driver), env);
    if (!cc && !cc_driver.empty()) return std::format("{}: the C compiler isn't found", cc_driver);
    if (!cc) return std::format("{}: the C compiler {} isn't beside it", cxx.string(), name);
    spec.cc = *cc;
    addProgram(spec.cc);
    // clang's dependency scanner beside it, for C++20 modules (CXX-006):
    // clang-scan-deps for clang++, clang-scan-deps-21 for clang++-21.
    if (kind == "clang") {
        std::string scanner = cxx.filename().string();
        if (auto at = scanner.find("clang++"); at != std::string::npos) {
            scanner.replace(at, 7, "clang-scan-deps");
            if (auto p = resolveProgram(cxx.parent_path() / scanner, env)) {
                spec.scan_deps = *p;
                addProgram(*p);
            }
        }
    }
    auto ar = resolveProgram("ar", env);
    if (!ar) return std::string("the archiver ar isn't found on PATH");
    spec.ar = *ar;
    addProgram(spec.ar);
    // Its search directories, in one call rather than one -print-prog-name
    // or -print-file-name per file: Jolt searches them as the driver does.
    auto dirs = Output({cxx.string(), "-print-search-dirs"}, with);
    if (!dirs) return std::format("{}: can't ask the compiler for its search directories", cxx.string());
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
            std::size_t c = rest.find(':', a);
            if (c == std::string::npos) c = rest.size();
            if (c > a) to->push_back(rest.substr(a, c - a));
            a = c + 1;
        }
    }
    auto v = Output({cxx.string(), "-E", "-v", "-x", "c++", "/dev/null", "-o", "/dev/null"}, with);
    if (!v) return std::format("{}: can't ask the compiler for its include directories", cxx.string());
    for (std::size_t k = 0; k < v->size();) {
        std::size_t nl = v->find('\n', k);
        std::string line = v->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? v->size() : nl + 1;
        if (line.starts_with("Target: ")) spec.target = trim(line.substr(8));
    }
    // -print-prog-name: its program directories, then <target>-<prog> and
    // <prog> on PATH, which it runs a program it doesn't find from.
    std::vector<const char*> progs = {"as", "ld"};
    if (kind == "gcc") progs = {"cc1", "cc1plus", "collect2", "as", "ld", "lto-wrapper", "liblto_plugin.so"};
    for (const char* prog : progs) {
        std::optional<fs::path> found;
        for (const auto& d : spec.program_dirs) {
            std::error_code ec;
            fs::path p = fs::path(d) / prog;
            if (fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0) {
                found = p.lexically_normal();
                break;
            }
        }
        if (!found && !spec.target.empty()) found = resolveProgram(spec.target + "-" + prog, env);
        if (!found) found = resolveProgram(prog, env);
        if (found) addProgram(*found);
    }
    // The driver may run the assembler, and collect2 the linker, by their
    // plain names from PATH, whatever -print-prog-name reports.
    for (const char* prog : {"as", "ld"}) {
        if (auto path = resolveProgram(prog, env)) addProgram(*path);
    }
    bool in = false;
    std::size_t k = 0;
    while (k < v->size()) {
        std::size_t nl = v->find('\n', k);
        std::string line = v->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? v->size() : nl + 1;
        if (line.starts_with("#include <...> search starts here:")) {
            in = true;
        } else if (line.starts_with("End of search list.")) {
            in = false;
        } else if (in) {
            std::string dir = trim(line);
            if (dir.ends_with(" (framework directory)")) dir = dir.substr(0, dir.size() - 22);
            std::error_code ec;
            spec.include_dirs.push_back(fs::weakly_canonical(dir, ec));
        }
    }
    // The runtime files, under the names the driver and the linker use.
    std::vector<fs::path> runtime;
    // The C library's own libraries (glibc's libpthread, libdl and librt are
    // part of libc) are C runtime files too.
    for (const char* rt : {"libstdc++.so", "libc++.so", "libc.so", "libm.so", "crt1.o", "crti.o", "crtn.o", "libgcc.a", "libgcc_s.so",
                           "libpthread.so", "libpthread.a", "libdl.so", "libdl.a", "librt.so", "librt.a", "libm.a", "libutil.so",
                           "libutil.a", "libresolv.so", "libresolv.a", "libatomic.so", "libatomic.a",
                           // The static C++ and gcc runtimes, for -static-libstdc++ and -static-libgcc.
                           "libstdc++.a", "libsupc++.a", "libgcc_eh.a"}) {
        if (auto path = FindLibraryFile(spec, rt)) runtime.push_back(*path);
    }
    TrialLink trial = trialLink(cxx, spec.cc, env);
    for (const auto& p : trial.programs) addProgram(p);
    for (const auto& p : trial.files) runtime.push_back(p);
    std::sort(runtime.begin(), runtime.end());
    runtime.erase(std::unique(runtime.begin(), runtime.end()), runtime.end());
    for (const auto& p : runtime) {
        if (std::find(spec.programs.begin(), spec.programs.end(), p) == spec.programs.end()) spec.runtime_files.push_back(p);
    }
    return spec;
}

std::string ProgramStamp() {
    static const std::string stamp = [] {
        std::error_code ec;
        fs::path self = fs::read_symlink("/proc/self/exe", ec);
        if (ec) return std::string();
        auto size = fs::file_size(self, ec);
        if (ec) return std::string();
        auto mtime = fs::last_write_time(self, ec).time_since_epoch().count();
        if (ec) return std::string();
        return std::format("{} {} {}", self.string(), size, mtime);
    }();
    return stamp;
}

bool WriteCacheFile(const std::string& file, std::string_view content) {
    std::error_code ec;
    fs::create_directories(fs::path(file).parent_path(), ec);
    static std::atomic<unsigned> serial{0};
    fs::path tmp = file;
    tmp += std::format(".tmp-{}-{}", ::getpid(), serial++);
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        f.close();
        if (!f) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

namespace {

bool inStore(const fs::path& p) { return p.lexically_normal().string().starts_with("/nix/store/"); }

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
constexpr std::string_view specHeader = "jolt toolchain spec 1";

std::string encodeSpec(const std::string& key, const ToolchainSpec& s) {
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
    if (s.sysroot) put("sysroot", *s.sysroot);
    for (const auto& p : s.runtime_files) put("runtime", p);
    put("cc", s.cc);
    put("cxx", s.cxx);
    put("ar", s.ar);
    for (const auto& p : s.program_dirs) put("program_dir", p);
    for (const auto& p : s.library_dirs) put("library_dir", p);
    put("target", s.target);
    put("scan_deps", s.scan_deps);
    put("end", "");
    return out;
}

std::optional<ToolchainSpec> decodeSpec(const std::string& key, std::string_view text) {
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
        else if (tag == "sysroot") s.sysroot = fs::path(v);
        else if (tag == "runtime") s.runtime_files.emplace_back(v);
        else if (tag == "cc") s.cc = v;
        else if (tag == "cxx") s.cxx = v;
        else if (tag == "ar") s.ar = v;
        else if (tag == "program_dir") s.program_dirs.emplace_back(v);
        else if (tag == "library_dir") s.library_dirs.emplace_back(v);
        else if (tag == "target") s.target = v;
        else if (tag == "scan_deps") s.scan_deps = v;
        else return std::nullopt;
    }
    if (s.kind.empty() || s.cxx.empty()) return std::nullopt;
    return s;
}

}  // namespace

bool StoreOnlyToolchainSpec(const ToolchainSpec& s) {
    auto ok = [](const fs::path& p) {
        std::error_code ec;
        return inStore(p) && fs::exists(p, ec);
    };
    std::vector<const std::vector<std::string>*> lists = {&s.programs, &s.include_dirs, &s.runtime_files};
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
    // The directories it searches: a file that appears in one outside the
    // store could change what discovery finds. They needn't exist.
    for (const auto* list : {&s.program_dirs, &s.library_dirs}) {
        for (const auto& p : *list) {
            if (!inStore(p)) return false;
        }
    }
    return true;
}

std::optional<std::string> ToolchainSpecKey(const std::string& kind, const std::string& cxx_driver, const EnvOverlay* env, const std::string& cc_driver) {
    std::string stamp = ProgramStamp();
    if (stamp.empty()) return std::nullopt;
    // A driver given by a path is used as given: it must be in the store.
    for (const auto& d : {cxx_driver, cc_driver}) {
        std::error_code ec;
        if (fs::path(d).has_parent_path() && !inStore(fs::absolute(d, ec))) return std::nullopt;
    }
    std::map<std::string, std::string> vars;  // the variables the drivers run with, of those that count
    for (char** e = environ; e && *e; ++e) {
        std::string_view kv = *e;
        auto eq = kv.find('=');
        if (eq == std::string_view::npos || !driverVariable(kv.substr(0, eq))) continue;
        vars[std::string(kv.substr(0, eq))] = std::string(kv.substr(eq + 1));
    }
    std::string key = std::format("{}\n{}\n{}\n{}\n", stamp, kind, cxx_driver, cc_driver);
    if (env) {
        for (const auto& [k, v] : *env) vars.erase(k);
        // As given, in order: the drivers run with exactly these.
        key += "env\n";
        for (const auto& [k, v] : *env) key += k + "=" + v + '\0';
    }
    key += "process\n";
    for (const auto& [k, v] : vars) key += k + "=" + v + '\0';
    // The PATH programs are found on: every directory of it in the store,
    // so that no program found, or not found, there can change.
    std::string path;
    bool given = false;
    if (env) {
        for (const auto& [k, v] : *env) {
            if (k == "PATH") path = v, given = true;
        }
    }
    if (!given) {
        const char* p = std::getenv("PATH");
        path = p ? p : "";
    }
    for (std::size_t k = 0; k <= path.size();) {
        std::size_t colon = path.find(':', k);
        if (colon == std::string::npos) colon = path.size();
        if (colon > k && !inStore(path.substr(k, colon - k))) return std::nullopt;
        k = colon + 1;
    }
    return key;
}

std::variant<ToolchainSpec, std::string> CachedToolchainSpec(const std::string& dir, const std::string& key,
                                                             const std::function<std::variant<ToolchainSpec, std::string>()>& discover) {
    fs::path file = fs::path(dir) / "toolchain-specs" / Hex(HashBytes(key));
    if (std::ifstream f(file, std::ios::binary); f) {
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (auto s = decodeSpec(key, text); s && StoreOnlyToolchainSpec(*s)) return *s;
    }
    auto found = discover();
    if (auto* s = std::get_if<ToolchainSpec>(&found); s && StoreOnlyToolchainSpec(*s)) WriteCacheFile(file, encodeSpec(key, *s));
    return found;
}

std::variant<ToolchainSpec, std::string> CachedDiscoverGnuToolchain(const std::string& kind, const std::string& cxx_driver, const EnvOverlay* env,
                                                                    const std::string& cc_driver, const std::string& dir) {
    auto discover = [&] { return DiscoverGnuToolchain(kind, cxx_driver, env, cc_driver); };
    auto key = dir.empty() ? std::nullopt : ToolchainSpecKey(kind, cxx_driver, env, cc_driver);
    if (!key) return discover();
    return CachedToolchainSpec(dir, *key, discover);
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
    if (!j.candidate_headers.empty()) {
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
