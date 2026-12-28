#include "engine/execute.hpp"
#include "files/paths.hpp"

#include "builtin/builtin.hpp"
#include "keep/store.hpp"
#include "cache/links.hpp"
#include "cache/shared_store.hpp"
#include "coverage/coverage.hpp"
#include "coverage/helper.hpp"
#include "cxx/check.hpp"
#include "cxx/embed.hpp"
#include "cxx/googletest.hpp"
#include "cxx/modules.hpp"
#include "cxx/primitives.hpp"
#include "cxx/resources.hpp"
#include "cxx/splitdebug.hpp"
#include "engine/output_filter.hpp"
#include "engine/terminal.hpp"
#include "golang/cacheprog.hpp"
#include "golang/modules.hpp"
#include "golang/primitives.hpp"
#include "rust/crates.hpp"
#include "rust/primitives.hpp"
#include "zig/primitives.hpp"
#include "dotnet/nuget.hpp"
#include "dotnet/primitives.hpp"
#include "java/maven.hpp"
#include "java/primitives.hpp"
#include "node/npm.hpp"
#include "node/primitives.hpp"
#include "flatbuffers/primitives.hpp"
#include "lint/lint.hpp"
#include "protobuf/primitives.hpp"
#include "perl/modules.hpp"
#include "python/packages.hpp"
#include "python/pytest.hpp"
#include "cmake/template.hpp"
#include "cmake/testrun.hpp"
#include "cxx/config.hpp"
#include "docs/docs.hpp"
#include "dsl/layout.hpp"
#include "k8s/k8s.hpp"
#include "k8s/manifests.hpp"
#include "ident/go.hpp"
#include "ident/rust.hpp"
#include "ident/run.hpp"
#include "meson/meson.hpp"
#include "ninja/ninja.hpp"
#include "autotools/autotools.hpp"
#include "oci/layout.hpp"
#include "publish/github.hpp"
#include "publish/put.hpp"
#include "oci/run.hpp"
#include "patch/patch.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/context.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <format>
#include <algorithm>
#include <mutex>
#include <sstream>
#include <numeric>
#include <tuple>
#include <random>
#include <ranges>
#include <set>
#include <type_traits>
#include <unordered_set>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

// How the tests of rule.cmake.test and rule.meson.test of one task instance
// wait for each other on this machine (CMAKE-003 rule 5, MESON-003 rule
// 5): each holds its instance's lock shared, or alone with RUN_SERIAL or
// is_parallel = false, and the RESOURCE_LOCKs it names.
gopp::sync::Mutex testLocksMu;
std::map<std::string, std::unique_ptr<gopp::sync::RWMutex>> testSerial;
std::map<std::string, std::unique_ptr<gopp::sync::Mutex>> testResources;

struct TestLocks {
    gopp::sync::RWMutex* serial = nullptr;
    bool alone = false;
    std::vector<gopp::sync::Mutex*> held;
    TestLocks() = default;
    TestLocks(const TestLocks&) = delete;
    TestLocks& operator=(const TestLocks&) = delete;
    ~TestLocks() {
        for (auto it = held.rbegin(); it != held.rend(); ++it) (*it)->unlock();
        if (serial && alone) serial->unlock();
        else if (serial) serial->unlock_shared();
    }
};

// The locks a test job of the instance takes, in one order.
void lockTest(TestLocks& l, const std::string& instance, const cmake::testrun::Exclusion& x) {
    std::vector<gopp::sync::Mutex*> named;
    {
        std::lock_guard lock(testLocksMu);
        auto& s = testSerial[instance];
        if (!s) s = std::make_unique<gopp::sync::RWMutex>();
        l.serial = s.get();
        for (const auto& k : x.locks) {
            auto& m = testResources[instance + "\n" + k];
            if (!m) m = std::make_unique<gopp::sync::Mutex>();
            named.push_back(m.get());
        }
    }
    l.alone = x.serial;
    if (l.alone) l.serial->lock();
    else l.serial->lock_shared();
    for (auto* m : named) {
        m->lock();
        l.held.push_back(m);
    }
}

namespace {

// Hands a job's CPUs to req.hold_cpus when its run ends, if it is set,
// instead of giving them back: declared after the grant, so that it runs
// first (ENGINE-003 rule 8).
struct CpusToCaller {
    const RunRequest& req;
    CpuGrant& grant;
    ~CpusToCaller() {
        if (req.hold_cpus && !grant.Cpus().empty()) req.hold_cpus(std::move(grant));
    }
};

// a / b as std::filesystem's operator/ writes it: b itself if it is
// absolute (on Windows also C:/...), otherwise b after a and a separator,
// without cleaning.
std::string slash(const std::string& a, const std::string& b) {
    if (!b.empty() && (b.front() == '/' || filepath::IsAbs(b))) return b;
    if (a.empty()) return b;
    return a.back() == '/' ? a + b : a + "/" + b;
}

// Where a job sees its staging directory's out, tmp, home, deps and tools
// (SANDBOX-001 rule 18).
constexpr const char* JobDir = "/jolt";

// s with each occurrence of the directory dir, alone or followed by a
// separator, replaced with to.
std::string ReplacePrefixPaths(std::string s, const std::string& dir, const std::string& to) {
    if (dir.empty()) return s;
    for (std::size_t at = 0; (at = s.find(dir, at)) != std::string::npos;) {
        const std::size_t end = at + dir.size();
        if (end < s.size() && s[end] != '/' && (std::isalnum(static_cast<unsigned char>(s[end])) || s[end] == '-' || s[end] == '_' || s[end] == '.')) {
            at = end;
            continue;
        }
        s.replace(at, dir.size(), to);
        at += to.size();
    }
    return s;
}

// p, lexically normal as std::filesystem's lexically_normal makes it: as
// filepath::Clean does, but keeping a trailing separator.
std::string normal(const std::string& p) {
    if (p.empty()) return p;
    std::string c = filepath::Clean(p).str();
    if (c != "/" && c != "." && (p.ends_with('/') || p.ends_with("/.") || p.ends_with("/.."))) c += "/";
    return c;
}

// The elements of p, as iterating a std::filesystem::path gives them: "/"
// first for an absolute path, and "" last for a trailing separator.
std::vector<std::string> elements(const std::string& p) {
    std::vector<std::string> out;
    std::size_t k = 0;
    if (p.starts_with('/')) {
        out.push_back("/");
        k = p.find_first_not_of('/');
        if (k == std::string::npos) return out;
    }
    while (k < p.size()) {
        std::size_t slashAt = p.find('/', k);
        if (slashAt == std::string::npos) {
            out.push_back(p.substr(k));
            break;
        }
        out.push_back(p.substr(k, slashAt - k));
        k = p.find_first_not_of('/', slashAt);
        if (k == std::string::npos) {
            out.push_back("");
            break;
        }
    }
    return out;
}

// The order of std::filesystem::path: a relative path first, then element
// by element.
struct PathLess {
    // The elements of a path one at a time, as elements() gives them,
    // without making them: the paths of a job's mounts are compared
    // thousands of times.
    struct Cursor {
        std::string_view p;
        std::size_t k = 0;
        enum { rootElement, element, trailing, done } state;
        explicit Cursor(std::string_view path) : p(path), state(path.starts_with('/') ? rootElement : element) {}
        std::optional<std::string_view> Next() {
            switch (state) {
            case rootElement:
                k = p.find_first_not_of('/');
                state = k == std::string_view::npos ? done : element;
                return std::string_view("/");
            case element: {
                if (k >= p.size()) {
                    state = done;
                    return std::nullopt;
                }
                const std::size_t slashAt = p.find('/', k);
                if (slashAt == std::string_view::npos) {
                    state = done;
                    return p.substr(k);
                }
                const std::string_view e = p.substr(k, slashAt - k);
                k = p.find_first_not_of('/', slashAt);
                if (k == std::string_view::npos) state = trailing;
                return e;
            }
            case trailing:
                state = done;
                return std::string_view();
            default: return std::nullopt;
            }
        }
    };
    bool operator()(const std::string& a, const std::string& b) const {
        bool ra = a.starts_with('/'), rb = b.starts_with('/');
        if (ra != rb) return rb;
        Cursor ea(a), eb(b);
        for (;;) {
            const auto x = ea.Next(), y = eb.Next();
            if (!x || !y) return !x && y.has_value();
            if (const int c = x->compare(*y)) return c < 0;
        }
    }
};

// p relative to base, as lexically_relative gives it: empty if it can't be.
std::string relativeTo(const std::string& p, const std::string& base) {
    auto [rel, err] = filepath::Rel(base, p);
    return err ? std::string() : rel.str();
}

// Whether a relative path, as lexically_relative gives it, leads out of its
// base: it is empty or starts with "..".
bool outside(const std::string& rel) { return rel.empty() || rel == ".." || rel.starts_with("../"); }

// p relative to base when it lies at or below it, as relativeTo gives it
// ("." for base itself); nothing when it doesn't. Two absolute paths that
// normal() cleaned, without a trailing separator, are compared as text,
// which gives what filepath::Rel gives for them without making a path for
// each: a job's staging asks this for each of its inputs against each of
// its views.
std::optional<std::string> below(const std::string& p, const std::string& base) {
    auto plain = [](const std::string& x) { return x.size() > 1 && x.front() == '/' && x.back() != '/'; };
    if (plain(p) && plain(base)) {
        if (p.size() == base.size()) return p == base ? std::optional<std::string>(".") : std::nullopt;
        if (p.size() < base.size() || p[base.size()] != '/' || p.compare(0, base.size(), base) != 0) return std::nullopt;
        return p.substr(base.size() + 1);
    }
    std::string rel = relativeTo(p, base);
    if (outside(rel)) return std::nullopt;
    return rel;
}

// The error's text, as strerror writes its errno.
std::string errText(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::strerror(e->Code);
    return err ? std::string(err.Error().view()) : std::string();
}

bool isRegular(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->Mode().IsRegular();
}

// A regular file with an execute permission bit: checked by its metadata,
// without reading it, so that staging an artifact again reads none of its
// files (CACHE-001 S11).
bool isExecutableFile(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->Mode().IsRegular() && (fi->Mode().Perm() & 0111) != 0;
}

bool isDirectory(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}

bool exists(const std::string& p) { return !os::Stat(p).second; }

// The type of p itself, a symbolic link not followed; none if it can't be
// looked at.
std::optional<os::FileMode> typeOf(const std::string& p) {
    auto [fi, err] = os::Lstat(p);
    if (err) return std::nullopt;
    return fi->Mode().Type();
}

bool fileOrLink(const std::string& p) {
    auto t = typeOf(p);
    return t && (t->IsRegular() || (*t & os::ModeSymlink));
}

// p made absolute, with the symbolic links of the part of it that exists
// resolved (std::filesystem's weakly_canonical); an error if a part can't
// be looked at.
std::pair<std::string, gopp::error> weaklyCanonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return {p, err};
    std::string head = abs.str(), tail;
    for (;;) {
        auto [real, rerr] = filepath::EvalSymlinks(head);
        if (!rerr) return {tail.empty() ? real.str() : filepath::Join(real, tail).str(), nullptr};
        if (!gopp::errors::Is(rerr, gopp::syscall::ENOENT_) && !gopp::errors::Is(rerr, gopp::syscall::ENOTDIR_)) return {p, rerr};
        std::string parent = filepath::Dir(head).str();
        if (parent == head) return {abs.str(), nullptr};
        tail = tail.empty() ? filepath::Base(head).str() : filepath::Join(filepath::Base(head), tail).str();
        head = parent;
    }
}

// p relative to base, both resolved as weakly_canonical resolves them
// (std::filesystem's relative); empty if it can't be.
std::string canonicalRelative(const std::string& p, const std::string& base) {
    auto [cp, perr] = weaklyCanonical(p);
    auto [cb, berr] = weaklyCanonical(base);
    if (perr || berr) return std::string();
    return relativeTo(cp, cb);
}

// p with its symbolic links resolved (std::filesystem's canonical); empty
// if it can't be.
std::string canonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return std::string();
    auto [real, rerr] = filepath::EvalSymlinks(abs);
    return rerr ? std::string() : real.str();
}

// The system library directories (SANDBOX-001 rule 3), of which a job's
// toolchain is only its runtime files.
constexpr std::string_view systemLibraryRoots[] = {"/lib",       "/lib32",      "/lib64",         "/libx32",          "/usr/lib",
                                                   "/usr/lib32", "/usr/lib64", "/usr/libx32", "/usr/local/lib", "/usr/local/lib64"};

// Whether p is /usr/<triple> or /usr/local/<triple>, where <triple> is a
// target triple such as aarch64-linux-gnu: the directory of a cross
// toolchain's target libraries (SANDBOX-001 rule 3).
bool crossTargetDir(std::string_view p) {
    for (std::string_view base : {"/usr/local/", "/usr/"}) {
        if (!p.starts_with(base)) continue;
        const std::string_view name = p.substr(base.size());
        if (name.find('/') == std::string_view::npos && name.find('-') != std::string_view::npos) return true;
    }
    return false;
}

bool systemLibraryRoot(std::string_view p) {
    for (auto r : systemLibraryRoots) {
        if (p == r) return true;
    }
    // A cross toolchain's /usr/<triple>/lib, lib32, lib64 and libx32, and
    // those of /usr/local/<triple>.
    const std::size_t slash = p.rfind('/');
    if (slash == std::string_view::npos) return false;
    const std::string_view base = p.substr(slash + 1);
    return (base == "lib" || base == "lib32" || base == "lib64" || base == "libx32") && crossTargetDir(p.substr(0, slash));
}

// Whether real, a directory with its links resolved, is a system library
// directory: one of the roots or a directory directly in one of them, such
// as the multiarch directory /usr/lib/x86_64-linux-gnu. A directory further
// below, such as /usr/lib/gcc/x86_64-linux-gnu/16, is the compiler's own.
bool systemLibraryDir(const std::string& real) {
    const std::string clean = filepath::Clean(real).str();
    return systemLibraryRoot(clean) || systemLibraryRoot(filepath::Dir(clean).str());
}

// Whether real, a directory with its links resolved, is a system library
// directory or holds one (/, /usr): a link to it can't be shown whole.
bool holdsSystemLibraryDir(const std::string& real) {
    const std::string clean = filepath::Clean(real).str();
    if (systemLibraryDir(clean) || crossTargetDir(clean)) return true;
    for (auto r : systemLibraryRoots) {
        if (clean == "/" || std::string_view(r).starts_with(clean + "/")) return true;
    }
    return false;
}

// Copies the file from to to, with from's permissions, replacing to if
// overwrite (std::filesystem's copy_file).
gopp::error copyFile(const std::string& from, const std::string& to, bool overwrite) {
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = in->Stat();
    if (serr) {
        in->Close();
        return serr;
    }
    const os::FileMode mode = fi->Mode() & (os::ModePerm | os::ModeSetuid | os::ModeSetgid | os::ModeSticky);
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | (overwrite ? os::O_TRUNC_ : os::O_EXCL_), mode);
    if (oerr) {
        in->Close();
        return oerr;
    }
    auto [n, cerr] = gopp::io::Copy(*out, *in);
    in->Close();
    if (!cerr) cerr = out->Chmod(mode);
    if (auto e = out->Close(); !cerr) cerr = e;
    return cerr;
}

// Writes text to p, replacing it; nothing if it can't be written, as an
// ofstream that fails.
void writeText(const std::string& p, std::string_view text) { os::WriteFile(p, text, 0666); }

// The files and symbolic links below top, and the empty directories, by
// their paths relative to base (CACHE-004, CACHE-005); links are kept only
// if links is set. The error that ended the walk, if any.
gopp::error treeEntries(const std::string& top, const std::string& base, bool links, std::vector<std::string>& out) {
    return filepath::WalkDir(top, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (p == top) return nullptr;
        const os::FileMode t = d->Type();
        if (t.IsRegular() || (links && (t & os::ModeSymlink)) || cache::IsEmptyDirectory(std::string(p))) out.push_back(relativeTo(std::string(p), base));
        return nullptr;
    });
}

// name on this process's PATH (ident::FindOnPath: with PATHEXT's
// extensions on Windows).
std::optional<std::string> onPath(const std::string& name) {
    auto [path, set] = os::LookupEnv("PATH");
    if (!set) return std::nullopt;
    return ident::FindOnPath(name, path.str());
}

// Stands for ${cpus} in a command until the job's CPUs are granted; text in
// recipes can't contain these control characters.
constexpr const char* cpusMarker = "\x01cpus\x01";

// The machine a job runs on, for errors (DSL-015).
std::string machineName() {
    auto [host, err] = os::Hostname();
    if (err || host.empty()) return "this machine";
    return host.str();
}

// p made absolute and lexically normal; p if the working directory isn't
// known.
std::string absoluteNormal(const std::string& p) {
    if (filepath::IsAbs(p)) return normal(p);
    auto [wd, err] = filepath::Getwd();
    return err ? p : normal(slash(wd.str(), p));
}

// p's directory as std::filesystem's parent_path gives it.
std::string parentPath(const std::string& p) {
    auto at = p.rfind('/');
    if (at == std::string::npos) return "";
    std::size_t end = p.find_last_not_of('/', at);
    if (end == std::string::npos) return "/";
    return p.substr(0, end + 1);
}

// p's last element as std::filesystem's filename gives it.
std::string fileName(const std::string& p) { return p.substr(p.rfind('/') + 1); }

std::string randomSuffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

// ENGINE-006: the job's line, then its output if there is any.
std::string report(const char* state, const std::string& name, const std::string& took, const std::string& output) {
    std::string s = std::format("{} {} ({})\n", state, name, took);
    if (!output.empty()) s += output.ends_with('\n') ? output : output + "\n";
    return s;
}

std::string seconds(std::chrono::steady_clock::duration d) {
    return TotalTimeText(d);
}

// What stops the work a job does itself, without a command: its downloads,
// fetches and pushes (ENGINE-003 rule 10). Its context is done once
// cancel, if set, stops the job, as a second interrupt does; then the job
// is cancelled and publishes nothing (CACHE-INV-002).
class TransferStop {
public:
    explicit TransferStop(std::shared_ptr<sandbox::Cancel> cancel) : cancel_(std::move(cancel)) {
        auto [ctx, stop] = gopp::context::WithCancel(gopp::context::Background());
        ctx_ = ctx;
        stop_ = stop;
        if (cancel_) cancel_->Attach([stop] { stop(); });
    }
    ~TransferStop() {
        if (cancel_) cancel_->Detach();
        stop_();
    }
    TransferStop(const TransferStop&) = delete;
    TransferStop& operator=(const TransferStop&) = delete;

    const gopp::ptr<gopp::context::Context>& Ctx() const { return ctx_; }
    bool Stopped() const { return cancel_ && cancel_->Stopped(); }

private:
    std::shared_ptr<sandbox::Cancel> cancel_;
    gopp::ptr<gopp::context::Context> ctx_;
    gopp::context::CancelFunc stop_;
};

}  // namespace

bool ViewsDependencies() {
#if defined(__linux__)
    return true;
#else
    return false;
#endif
}

namespace {

// How a dependency's file is placed in a job's staging directory where its
// sandbox can't show the local cache's own (ViewsDependencies): a hard
// link, which the job only reads; on Windows each job's own copy
// (SANDBOX-001 rule 17, ADR-0020), as a hard link shares the cache file's
// ACL, which the job's grant of read access would change for every job.
#if defined(_WIN32)
constexpr cache::LocalCache::Place depPlace = cache::LocalCache::Place::copy;
#else
constexpr cache::LocalCache::Place depPlace = cache::LocalCache::Place::link;
#endif

std::atomic<std::size_t> stagingJobs{0};
std::atomic<std::size_t> peakStagingJobs{0};

// Counts a job as staging from when it gathers its staging until it ends.
class StagingJob {
public:
    StagingJob() {
        const std::size_t now = stagingJobs.fetch_add(1) + 1;
        std::size_t peak = peakStagingJobs.load();
        while (now > peak && !peakStagingJobs.compare_exchange_weak(peak, now)) {
        }
    }
    ~StagingJob() { stagingJobs.fetch_sub(1); }
    StagingJob(const StagingJob&) = delete;
    StagingJob& operator=(const StagingJob&) = delete;
};

// What an msvc toolchain's programs report themselves as (CXX-001 rule 3,
// CXX-004 rule 13): clang-cl's --version names clang, llvm-lib's /? LLVM,
// lld-link's --version LLD; Microsoft's cl, lib and link name none of
// them. Asked once per program a process runs, by its path on this machine:
// a toolchain's programs are files of an artifact, which don't change.
gopp::sync::Mutex msvcFlavorsMu;
std::map<std::string, bool> msvcFlavors;  // "<what>\n<path>" -> whether it reports as LLVM's

bool reportsAs(const char* what, const std::string& program, const std::string& option, std::string_view name) {
    if (program.empty()) return false;
    const std::string key = std::string(what) + "\n" + program;
    {
        std::lock_guard lock(msvcFlavorsMu);
        if (auto it = msvcFlavors.find(key); it != msvcFlavors.end()) return it->second;
    }
    std::string failed;
    ident::OutputOptions o;
    o.failed_output = &failed;
    auto out = ident::Output({program, option}, o);
    const std::string text = out ? *out : failed;
    const bool is = text.find(name) != std::string::npos;
    std::lock_guard lock(msvcFlavorsMu);
    msvcFlavors[key] = is;
    return is;
}

cxx::MsvcFlavor MsvcFlavorOf(const std::string& cl, const std::string& lib, const std::string& link) {
    cxx::MsvcFlavor f;
    f.clang_cl = reportsAs("cl", cl, "--version", "clang");
    f.llvm_lib = reportsAs("lib", lib, "/?", "LLVM");
    f.lld_link = reportsAs("link", link, "--version", "LLD");
    return f;
}

}  // namespace

std::size_t PeakStagingJobs() { return peakStagingJobs.load(); }

void ResetPeakStagingJobs() { peakStagingJobs.store(stagingJobs.load()); }

std::string TimeLimitText(std::int64_t seconds) {
    if (seconds > 0 && seconds % 3600 == 0) return std::format("{} h", seconds / 3600);
    if (seconds > 0 && seconds % 60 == 0) return std::format("{} min", seconds / 60);
    return std::format("{} s", seconds);
}

namespace {

// A configuration's key among the toolchains found: its name and execution
// platform, since the builtin configuration host stands for one per
// execution platform (RUST-001 rule 8).
std::string toolchainKey(const dsl::Config& c) { return c.name + "\n" + c.exec_os + "/" + c.exec_arch; }

}  // namespace

std::variant<Executor::Toolchain, std::string> Executor::toolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownToolchains_ : toolchains_;
    const std::string key = toolchainKey(c);
    {
        std::lock_guard lock(mu_);
        if (auto it = known.find(key); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose (DIST-001), which may
    // take a while to be known: waited for outside discoverMu_, so that
    // other configurations' jobs don't wait for it.
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "cxx");
    if (remote) {
        auto& id = *remote;
        std::variant<Toolchain, std::string> result;
        if (auto* e = std::get_if<std::string>(&id)) {
            result = *e;
        } else {
            // This machine's installed toolchain of the same kind, if it has
            // one, for what the client resolves itself as for a local build,
            // such as system libraries (DIST-001, DSL-018).
            // Found once, and kept as this machine's own, which the
            // client's offer names (DIST-001 rule 27).
            Toolchain t;
            {
                std::lock_guard discovering(discoverMu_);
                std::optional<std::variant<Toolchain, std::string>> local;
                {
                    std::lock_guard lock(mu_);
                    if (auto it = ownToolchains_.find(key); it != ownToolchains_.end()) local = it->second;
                }
                if (!local) {
                    local = discoverToolchain(c);
                    if (!stopped()) {
                        std::lock_guard lock(mu_);
                        ownToolchains_.emplace(key, *local);
                    }
                }
                if (auto* lt = std::get_if<Toolchain>(&*local)) t = std::move(*lt);
            }
            if (const dsl::Toolchain* named = c.CxxToolchain()) t.spec.kind = named->kind;
            // Its identity and target are the workers' (DIST-001, RUST-001
            // rule 8).
            t.identity = std::get<ChosenToolchain>(id).identity;
            t.spec.target = std::get<ChosenToolchain>(id).triple;
            t.chosen = true;
            result = std::move(t);
        }
        std::lock_guard lock(mu_);
        return known.emplace(key, std::move(result)).first->second;
    }
    // One discovery at a time: the jobs that start together wait for it.
    std::lock_guard discovering(discoverMu_);
    {
        std::lock_guard lock(mu_);
        if (auto it = known.find(key); it != known.end()) return it->second;
    }
    auto result = discoverToolchain(c);
    // A discovery the build's stop cancelled isn't kept (ENGINE-003 rule 14).
    if (stopped()) return result;
    std::lock_guard lock(mu_);
    return known.emplace(key, std::move(result)).first->second;
}

namespace {

// Fails the client's work it is given when it goes, unless done is set:
// work that returns early with an error (ENGINE-006 rule 23), whose error
// is the job's or the build's.
struct FailsUnlessDone {
    Work& w;
    bool done = false;
    ~FailsUnlessDone() {
        if (!done) w.Fail();
    }
};

// A configuration's go, rust or python toolchain of this machine, or with --remote
// the scheduler's choice (DIST-001): this machine's of the same kind, if it
// has one, for what the client resolves itself, with the chosen identity.
template <class T>
std::variant<T, std::string> withRemoteIdentity(const std::optional<std::variant<Executor::ChosenToolchain, std::string>>& remote,
                                                const std::function<std::variant<T, std::string>()>& discover) {
    if (!remote) return discover();
    if (auto* e = std::get_if<std::string>(&*remote)) return *e;
    T t;
    if (auto local = discover(); std::holds_alternative<T>(local)) t = std::get<T>(std::move(local));
    const auto& chosen = std::get<Executor::ChosenToolchain>(*remote);
    t.identity = chosen.identity;
    t.store_paths.clear();  // the scheduler's choice, not this machine's Nix toolchain
    // A rust toolchain's host triple is that of the workers' rustc, not of
    // this machine's, if it has one (RUST-001 rule 8, DIST-001).
    if constexpr (std::is_same_v<T, ident::RustToolchain>) t.host = chosen.triple;
    return t;
}

}  // namespace

std::variant<ident::GoToolchain, std::string> Executor::goToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownGoToolchains_ : goToolchains_;
    {
        std::lock_guard discovering(goMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose, waited for outside
    // goMu_ (DIST-001).
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "go");
    std::lock_guard discovering(goMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::GoToolchain>(remote, [&] {
        // This machine's own, kept as such (DIST-001 rule 27).
        if (!remote) return discoverGo(c);
        if (auto it = ownGoToolchains_.find(c.name); it != ownGoToolchains_.end()) return it->second;
        return ownGoToolchains_.emplace(c.name, discoverGo(c)).first->second;
    });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::GoToolchain, std::string> Executor::discoverGo(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs, whose
    // configuration names no definition (DIST-001, DIST-002).
    if (goLookup_) {
        if (auto g = goLookup_(c)) return *g;
    }
    const dsl::Toolchain* named = c.GoToolchain();
    if (!named) return std::format("the configuration \"{}\" names no go toolchain", c.name);
    // Reported as toolchain.discover <configuration> go (ENGINE-006 rule
    // 23): at the default level only if go env ran, rather than a kept
    // discovery being used (IDENT-003).
    auto discovery = work("toolchain.discover", c.name + " go");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // On the PATH of the build's Nix environment, or of this process
    // (IDENT-001 rule 15, DIST-005).
    auto exe = findProgram("go");
    if (!exe) return std::format("the configuration \"{}\" names the toolchain \"{}\", but go isn't on the PATH of {}", c.name, named->name, machineName());
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverGo(absoluteNormal(*exe), index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs go: {}", c.name, *e);
    auto& g = std::get<ident::GoToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named->version, g.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no go of that version: {} is "
                           "version {}",
                           c.name, named->name, named->version, g.exe, g.version);
    }
    failed.done = true;
    return g;
}

std::variant<ident::ZigToolchain, std::string> Executor::zigToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownZigToolchains_ : zigToolchains_;
    {
        std::lock_guard discovering(zigMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose, waited for outside
    // zigMu_ (DIST-001).
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "zig");
    std::lock_guard discovering(zigMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::ZigToolchain>(remote, [&] { return discoverZig(c); });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::ZigToolchain, std::string> Executor::discoverZig(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs, whose
    // configuration names no definition (DIST-001, DIST-002).
    if (zigLookup_) {
        if (auto z = zigLookup_(c)) return *z;
    }
    const dsl::Toolchain* named = c.ZigToolchain();
    if (!named) return std::format("the configuration \"{}\" names no zig toolchain", c.name);
    // Reported as toolchain.discover <configuration> zig (ENGINE-006 rule
    // 23): at the default level only if zig ran, rather than a kept
    // discovery being used (IDENT-003).
    auto discovery = work("toolchain.discover", c.name + " zig");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // On the PATH of the build's Nix environment, or of this process
    // (ZIG-001 rule 1, DIST-005).
    auto exe = findProgram("zig");
    if (!exe) return std::format("the configuration \"{}\" names the toolchain \"{}\", but zig isn't on the PATH of {}", c.name, named->name, machineName());
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverZig(absoluteNormal(*exe), index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs zig: {}", c.name, *e);
    auto& z = std::get<ident::ZigToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named->version, z.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no zig of that version: {} is "
                           "version {}",
                           c.name, named->name, named->version, z.exe, z.version);
    }
    failed.done = true;
    return z;
}

std::variant<ident::DotnetToolchain, std::string> Executor::dotnetToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownDotnetToolchains_ : dotnetToolchains_;
    {
        std::lock_guard discovering(dotnetMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose, waited for outside
    // dotnetMu_ (DIST-001 rule 10).
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "dotnet");
    std::lock_guard discovering(dotnetMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::DotnetToolchain>(remote, [&] { return discoverDotnet(c); });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::DotnetToolchain, std::string> Executor::discoverDotnet(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs (DIST-001,
    // DIST-002).
    if (dotnetLookup_) {
        if (auto t = dotnetLookup_(c)) return *t;
    }
    const dsl::Toolchain* named = c.DotnetToolchain();
    if (!named) return std::format("the configuration \"{}\" names no dotnet toolchain", c.name);
    // An SDK a task provides is read by the jobs that use it, where it is
    // staged (DOTNET-001 rule 4); a job that doesn't read it never uses the
    // dotnet on PATH in its place.
    if (!named->task.empty()) {
        return std::format("the configuration \"{}\" names the dotnet toolchain \"{}\", whose SDK the task \"{}\" provides, but the job doesn't read it",
                           c.name, named->name, named->task);
    }
    auto discovery = work("toolchain.discover", c.name + " dotnet");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // On the PATH of the build's Nix environment, or of this process, not
    // by the machine's DOTNET_ROOT (DOTNET-001 rule 1, DIST-005).
    auto exe = findProgram("dotnet");
    if (!exe) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\", but dotnet isn't on the PATH of {}", c.name, named->name, machineName());
    }
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverDotnet(absoluteNormal(*exe), named->target_framework, index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) {
        return std::format("the configuration \"{}\" names the dotnet toolchain \"{}\"{}: {}", c.name, named->name,
                           named->target_framework.empty() ? std::string() : std::format(" for {}", named->target_framework), *e);
    }
    auto& t = std::get<ident::DotnetToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named->version, t.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no .NET SDK of that version: {} "
                           "is version {}",
                           c.name, named->name, named->version, t.exe, t.version);
    }
    failed.done = true;
    return t;
}

std::variant<ident::JavaToolchain, std::string> Executor::javaToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownJavaToolchains_ : javaToolchains_;
    {
        std::lock_guard discovering(javaMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose, waited for outside
    // javaMu_ (DIST-001).
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "java");
    std::lock_guard discovering(javaMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::JavaToolchain>(remote, [&] { return discoverJava(c); });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::JavaToolchain, std::string> Executor::discoverJava(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs, whose
    // configuration names no definition (DIST-001, DIST-002).
    if (javaLookup_) {
        if (auto j = javaLookup_(c)) return *j;
    }
    const dsl::Toolchain* named = c.JavaToolchain();
    if (!named) return std::format("the configuration \"{}\" names no java toolchain", c.name);
    // Reported as toolchain.discover <configuration> java (ENGINE-006 rule
    // 23): at the default level only if javac ran, rather than a kept
    // discovery being used (IDENT-003).
    auto discovery = work("toolchain.discover", c.name + " java");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // On the PATH of the build's Nix environment, or of this process; never
    // by JAVA_HOME (JAVA-001 rule 1, DIST-005).
    auto exe = findProgram("javac");
    if (!exe) return std::format("the configuration \"{}\" names the toolchain \"{}\", but javac isn't on the PATH of {}", c.name, named->name, machineName());
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverJava(absoluteNormal(*exe), index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs a JDK: {}", c.name, *e);
    auto& j = std::get<ident::JavaToolchain>(found);
    // Of the definition's version (DSL-023, JAVA-001 rule 11).
    if (!dsl::ToolchainVersionMatches(named->version, j.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no JDK of that version: {} is "
                           "version {}",
                           c.name, named->name, named->version, j.javac, j.version);
    }
    failed.done = true;
    return j;
}

std::variant<ident::NodeToolchain, std::string> Executor::nodeToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownNodeToolchains_ : nodeToolchains_;
    {
        std::lock_guard discovering(nodeMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose, waited for outside
    // nodeMu_ (DIST-001).
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "node");
    std::lock_guard discovering(nodeMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::NodeToolchain>(remote, [&] { return discoverNode(c); });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::NodeToolchain, std::string> Executor::discoverNode(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs, whose
    // configuration names no definition (DIST-001, DIST-002).
    if (nodeLookup_) {
        if (auto n = nodeLookup_(c)) return *n;
    }
    const dsl::Toolchain* named = c.NodeToolchain();
    if (!named) return std::format("the configuration \"{}\" names no node toolchain", c.name);
    // Reported as toolchain.discover <configuration> node (ENGINE-006 rule
    // 23): at the default level only if node ran.
    auto discovery = work("toolchain.discover", c.name + " node");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // On the PATH of the build's Nix environment, or of this process
    // (NODE-001 rule 1, DIST-005).
    auto exe = findProgram("node");
    if (!exe) return std::format("the configuration \"{}\" names the toolchain \"{}\", but node isn't on the PATH of {}", c.name, named->name, machineName());
    auto npm = findProgram("npm");
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverNode(absoluteNormal(*exe), npm ? absoluteNormal(*npm) : std::string(), index_, cache_.Dir(), env, nixPath,
                                     probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs node: {}", c.name, *e);
    auto& n = std::get<ident::NodeToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named->version, n.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no node of that version: {} is "
                           "version {}",
                           c.name, named->name, named->version, n.node, n.version);
    }
    failed.done = true;
    return n;
}

std::variant<ident::RustToolchain, std::string> Executor::rustToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownRustToolchains_ : rustToolchains_;
    {
        std::lock_guard discovering(rustMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity the scheduler chose, waited for outside
    // rustMu_ (DIST-001).
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "rust");
    std::lock_guard discovering(rustMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::RustToolchain>(remote, [&] {
        // This machine's own, kept as such (DIST-001 rule 27).
        if (!remote) return discoverRust(c);
        if (auto it = ownRustToolchains_.find(c.name); it != ownRustToolchains_.end()) return it->second;
        return ownRustToolchains_.emplace(c.name, discoverRust(c)).first->second;
    });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::RustToolchain, std::string> Executor::discoverRust(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs, whose
    // configuration names no definition (DIST-001, DIST-002).
    if (rustLookup_) {
        if (auto r = rustLookup_(c)) return *r;
    }
    const dsl::Toolchain* named = c.RustToolchain();
    if (!named) return std::format("the configuration \"{}\" names no rust toolchain", c.name);
    // Reported as toolchain.discover <configuration> rust (ENGINE-006 rule
    // 23): at the default level only if rustc ran, rather than a kept
    // discovery being used (IDENT-003).
    auto discovery = work("toolchain.discover", c.name + " rust");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // rustc and cargo on the PATH of the build's Nix environment, or of
    // this process (RUST-001, DIST-005).
    auto rustc = findProgram("rustc");
    if (!rustc) return std::format("the configuration \"{}\" names the toolchain \"{}\", but rustc isn't on the PATH of {}", c.name, named->name, machineName());
    auto cargo = findProgram("cargo");
    if (!cargo) return std::format("the configuration \"{}\" names the toolchain \"{}\", but cargo isn't on the PATH of {}", c.name, named->name, machineName());
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverRust(absoluteNormal(*rustc), absoluteNormal(*cargo), index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs rust: {}", c.name, *e);
    auto& r = std::get<ident::RustToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named->version, r.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no rust of that version: {} is "
                           "version {}",
                           c.name, named->name, named->version, r.rustc, r.version);
    }
    failed.done = true;
    return r;
}

std::variant<ident::PythonToolchain, std::string> Executor::pythonToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownPythonToolchains_ : pythonToolchains_;
    {
        std::lock_guard discovering(pythonMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity of the interpreter the scheduler chose
    // among the workers' (PYTHON-001 rules 1 and 8, DIST-001 rule 10),
    // waited for outside pythonMu_.
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "python");
    std::lock_guard discovering(pythonMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::PythonToolchain>(remote, [&] {
        // This machine's own, kept as such (DIST-001 rule 27).
        if (!remote) return discoverPython(c);
        if (auto it = ownPythonToolchains_.find(c.name); it != ownPythonToolchains_.end()) return it->second;
        return ownPythonToolchains_.emplace(c.name, discoverPython(c)).first->second;
    });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::PythonToolchain, std::string> Executor::discoverPython(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs (DIST-001).
    if (pythonLookup_) {
        if (auto p = pythonLookup_(c)) return *p;
    }
    const dsl::Toolchain* named = c.PythonToolchain();
    if (!named) return std::format("the configuration \"{}\" names no python toolchain", c.name);
    // Reported as toolchain.discover <configuration> python (ENGINE-006
    // rule 23), at the default level only if the interpreter ran.
    auto discovery = work("toolchain.discover", c.name + " python");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // python3 on the PATH of the build's Nix environment, or of this
    // process (PYTHON-001 rule 1, DIST-005).
    auto exe = findProgram("python3");
    if (!exe) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\", but python3 isn't on the PATH of {}", c.name, named->name,
                           machineName());
    }
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverPython(absoluteNormal(*exe), index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs python: {}", c.name, *e);
    auto& p = std::get<ident::PythonToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named->version, p.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no python3 of that version: {} "
                           "is version {}",
                           c.name, named->name, named->version, p.exe, p.version);
    }
    failed.done = true;
    return p;
}

std::variant<ident::PerlToolchain, std::string> Executor::perlToolchain(const dsl::Config& c, bool own) {
    // A local job's, with --remote, is this machine's own (DIST-006).
    own = own && remoteToolchain_;
    auto& known = own ? ownPerlToolchains_ : perlToolchains_;
    {
        std::lock_guard discovering(perlMu_);
        if (auto it = known.find(c.name); it != known.end()) return it->second;
    }
    // With --remote, the identity of the interpreter the scheduler chose
    // among the workers' (PERL-001 rules 1 and 9, DIST-001 rule 10),
    // waited for outside perlMu_.
    std::optional<std::variant<ChosenToolchain, std::string>> remote;
    if (remoteToolchain_ && !own) remote = remoteToolchain_(c, "perl");
    std::lock_guard discovering(perlMu_);
    if (auto it = known.find(c.name); it != known.end()) return it->second;
    auto found = withRemoteIdentity<ident::PerlToolchain>(remote, [&] {
        // This machine's own, kept as such (DIST-001 rule 27).
        if (!remote) return discoverPerl(c);
        if (auto it = ownPerlToolchains_.find(c.name); it != ownPerlToolchains_.end()) return it->second;
        return ownPerlToolchains_.emplace(c.name, discoverPerl(c)).first->second;
    });
    return known.emplace(c.name, std::move(found)).first->second;
}

std::variant<ident::PerlToolchain, std::string> Executor::discoverPerl(const dsl::Config& c) {
    // On a worker, the toolchain of the identity the job needs (DIST-001).
    if (perlLookup_) {
        if (auto p = perlLookup_(c)) return *p;
    }
    // The configuration's, or the builtin perl if it names none (PERL-001
    // rule 11).
    const dsl::Toolchain& named = c.PerlToolchainOrBuiltin();
    // Reported as toolchain.discover <configuration> perl (ENGINE-006
    // rule 23), at the default level only if the interpreter ran.
    auto discovery = work("toolchain.discover", c.name + " perl");
    FailsUnlessDone failed{*discovery};
    bool ran = false;
    // perl on the PATH of the build's Nix environment, or of this process
    // (PERL-001 rule 1, DIST-005).
    auto exe = findProgram("perl");
    if (!exe) {
        if (!c.PerlToolchain()) return std::format("the configuration \"{}\" uses the builtin toolchain perl, but perl isn't on the PATH of {}", c.name, machineName());
        return std::format("the configuration \"{}\" names the toolchain \"{}\", but perl isn't on the PATH of {}", c.name, named.name, machineName());
    }
    ident::EnvOverlay env;
    std::string nixPath;
    if (nix_ && nixVariables_) {
        env = nix_->variables;
        nixPath = nix_->Variable("PATH").value_or("");
    }
    auto found = ident::DiscoverPerl(absoluteNormal(*exe), index_, cache_.Dir(), env, nixPath, probe_toolchains_, &ran);
    if (ran) discovery->Did();
    if (auto* e = std::get_if<std::string>(&found)) return std::format("the configuration \"{}\" needs perl: {}", c.name, *e);
    auto& p = std::get<ident::PerlToolchain>(found);
    // Of the definition's version (DSL-023).
    if (!dsl::ToolchainVersionMatches(named.version, p.version)) {
        return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no perl of that version: {} "
                           "is version {}",
                           c.name, named.name, named.version, p.exe, p.version);
    }
    failed.done = true;
    return p;
}

std::optional<ident::Digest> Executor::OwnIdentity(const dsl::Config& c, const std::string& which) {
    if (!remoteToolchain_) return std::nullopt;
    if (which == "go") {
        auto g = goToolchain(c, true);
        if (auto* t = std::get_if<ident::GoToolchain>(&g)) return t->identity;
    } else if (which == "rust") {
        auto r = rustToolchain(c, true);
        if (auto* t = std::get_if<ident::RustToolchain>(&r)) return t->identity;
    } else if (which == "zig") {
        auto z = zigToolchain(c, true);
        if (auto* t = std::get_if<ident::ZigToolchain>(&z)) return t->identity;
    } else if (which == "python") {
        auto p = pythonToolchain(c, true);
        if (auto* t = std::get_if<ident::PythonToolchain>(&p)) return t->identity;
    } else if (which == "perl") {
        auto p = perlToolchain(c, true);
        if (auto* t = std::get_if<ident::PerlToolchain>(&p)) return t->identity;
    } else if (which == "dotnet") {
        auto d = dotnetToolchain(c, true);
        if (auto* t = std::get_if<ident::DotnetToolchain>(&d)) return t->identity;
    } else if (which == "java") {
        auto j = javaToolchain(c, true);
        if (auto* t = std::get_if<ident::JavaToolchain>(&j)) return t->identity;
    } else if (which == "node") {
        auto n = nodeToolchain(c, true);
        if (auto* t = std::get_if<ident::NodeToolchain>(&n)) return t->identity;
    } else if (which == "cxx") {
        auto x = toolchain(c, true);
        if (auto* t = std::get_if<Toolchain>(&x)) return t->identity;
    }
    return std::nullopt;
}

std::optional<std::string> Executor::RustCoverageError(const dsl::Config& c) {
    if (remoteToolchain_) return std::nullopt;
    auto r = rustToolchain(c, false);
    const auto* t = std::get_if<ident::RustToolchain>(&r);
    if (!t) return std::nullopt;
    std::string profdata, llvmCov;
    auto e = RustCoverageTools(*t, nullptr, c.RustToolchain() ? c.RustToolchain()->name : std::string("rust"), profdata, llvmCov);
    if (e.empty()) return std::nullopt;
    return e;
}

std::optional<std::string> Executor::ClangTidyError(const dsl::Config& c) {
    if (remoteToolchain_) return std::nullopt;
    auto x = toolchain(c, false);
    const auto* t = std::get_if<Toolchain>(&x);
    if (!t) return std::nullopt;
    auto found = clangTidy(c, *t, nullptr);
    if (auto* e = std::get_if<std::string>(&found)) return *e;
    return std::nullopt;
}

std::optional<std::string> Executor::SplitDebugError(const dsl::Config& c, const std::vector<std::string>& programs) {
    if (remoteToolchain_ || programs.empty()) return std::nullopt;
    auto x = toolchain(c, false);
    const auto* t = std::get_if<Toolchain>(&x);
    if (!t) return std::nullopt;
    const dsl::Toolchain* named = c.CxxToolchain();
    for (const auto& p : programs) {
        const std::string& found = p == "objcopy" ? t->spec.objcopy : p == "dsymutil" ? t->spec.dsymutil : t->spec.strip;
        if (!found.empty()) continue;
        const std::string prog = p == "objcopy" && t->spec.kind == "clang" ? "llvm-objcopy" : p;
        return std::format("the toolchain \"{}\" of the configuration \"{}\" has no {} on {}: it is looked for in the toolchain's program directories "
                           "and its drivers' directories, also with its target as a prefix",
                           named ? named->name : t->spec.kind, c.name, prog, machineName());
    }
    return std::nullopt;
}

std::optional<std::string> Executor::ResourceCompilerError(const dsl::Config& c) {
    if (remoteToolchain_) return std::nullopt;
    auto x = toolchain(c, false);
    const auto* t = std::get_if<Toolchain>(&x);
    if (!t || !t->spec.rc.empty()) return std::nullopt;
    const dsl::Toolchain* named = c.CxxToolchain();
    const std::string prog = cxx::ResourceCompilerName(t->spec.kind);
    return std::format("the toolchain \"{}\" of the configuration \"{}\" has no {} on {}: it is looked for in the toolchain's program directories and "
                       "its drivers' directories, also with its target as a prefix",
                       named ? named->name : t->spec.kind, c.name, prog, machineName());
}

std::variant<Executor::ClangTidy, std::string> Executor::clangTidy(const dsl::Config& c, const Toolchain& t, const Root* image) {
    const dsl::Toolchain* named = c.CxxToolchain();
    const std::string name = named ? named->name : t.spec.kind;
    std::vector<std::string> looked;
    auto none = [&]() -> std::string {
        std::string places;
        for (std::size_t k = 0; k < looked.size(); ++k) places += (k == 0 ? "" : k + 1 == looked.size() ? " and " : ", ") + looked[k];
        return std::format("the toolchain \"{}\" of the configuration \"{}\" has no clang-tidy on {}{}: rule.cxx.tidy looked in {}; a toolchain "
                           "definition sets clang_tidy, and a toolchain task exports it (export toolchain {{ clang_tidy = ... }})",
                           name, c.name, machineName(), image ? std::format(" in the image {}", image->fs.digest) : std::string(), places);
    };
    const std::string cc = t.spec.cc.empty() ? t.spec.cxx : t.spec.cc;
    ClangTidy out;
    if (image) {
        // Inside the image, as its drivers are (SANDBOX-008).
        std::optional<std::string> exe;
        if (named && !named->clang_tidy.empty()) {
            exe = inRoot(*image, named->clang_tidy);
            if (!exe) looked.push_back(std::format("the clang_tidy {} of its definition", named->clang_tidy));
        } else {
            const std::string dir = parentPath(cc);
            if (!dir.empty()) exe = inRoot(*image, slash(dir, "clang-tidy"));
            if (!exe) looked.push_back(std::format("the directory of its C driver {}", dir));
            if (!exe) exe = inRoot(*image, "clang-tidy");
            if (!exe) looked.push_back(std::format("the image's PATH {}", image->path));
        }
        if (!exe) return none();
        out.exe = *exe;
        out.identity = rootIdentity(*image, *exe);
        return out;
    }
    std::string exe;
    // On a worker, the one it reported with the toolchain (rule 12).
    std::optional<ident::Digest> given;
    if (clangTidyLookup_) {
        if (auto g = clangTidyLookup_(c)) {
            exe = g->exe;
            given = g->identity;
        }
    }
    if (!exe.empty()) {
        // Given: not looked up.
    } else if (named && !named->clang_tidy.empty()) {
        // The definition's (DSL-023).
        if (isRegular(named->clang_tidy)) exe = named->clang_tidy;
        else looked.push_back(std::format("the clang_tidy {} of its definition", named->clang_tidy));
    } else {
        // Beside its C driver, as named or as the file it resolves to.
        std::vector<std::string> dirs;
        for (const std::string& d : {parentPath(cc), parentPath(canonical(cc))}) {
            if (!d.empty() && std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
        }
        for (const auto& d : dirs) {
            if (exe.empty() && isRegular(slash(d, "clang-tidy"))) exe = slash(d, "clang-tidy");
        }
        if (exe.empty()) {
            std::string ds;
            for (const auto& d : dirs) ds += (ds.empty() ? "" : " and ") + d;
            looked.push_back(std::format("the directory of its C driver {}", ds.empty() ? std::string("(none)") : ds));
            // On PATH, as the C driver is found on it: inside the build's
            // Nix environment, its PATH (DIST-005).
            if (auto p = findProgram("clang-tidy")) exe = absoluteNormal(*p);
            else if (nix_ && nixVariables_) looked.push_back(std::format("the PATH of the build's Nix environment {}", nix_->Variable("PATH").value_or("")));
            else looked.push_back(std::format("the PATH {}", os::Getenv("PATH").str()));
        }
    }
    if (exe.empty()) return none();
    const std::string real = canonical(exe);
    auto id = given ? std::optional<std::variant<ident::Digest, ident::StorePathFile>>(*given) : identify(real.empty() ? exe : real);
    if (!id) return std::format("the clang-tidy {} of the toolchain \"{}\" can't be read", exe, name);
    out.exe = exe;
    out.identity = *id;
    out.mounts.push_back(exe);
    if (!real.empty() && real != exe) out.mounts.push_back(real);
    const std::string bin = parentPath(real.empty() ? exe : real);
    if (ident::InNixStore(bin)) {
        // Its store closure, where its libraries and resource directory are.
        auto closure = ident::StoreClosureOf(real.empty() ? exe : real, "clang-tidy", cache_.Dir(),
                                             nix_ ? nix_->Variable("PATH").value_or("") : std::string());
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        for (const auto& p : std::get<std::vector<std::string>>(closure)) out.mounts.push_back(p);
    } else if (const std::string res = normal(slash(slash(bin, ".."), "lib/clang")); isDirectory(res)) {
        // Its builtin headers, in its resource directory.
        out.mounts.push_back(res);
    }
    return out;
}

std::optional<ident::Digest> Executor::OwnClangTidy(const dsl::Config& c) {
    auto x = toolchain(c, true);
    const auto* t = std::get_if<Toolchain>(&x);
    if (!t) return std::nullopt;
    auto found = clangTidy(c, *t, nullptr);
    const auto* ct = std::get_if<ClangTidy>(&found);
    if (!ct) return std::nullopt;
    if (const auto* d = std::get_if<ident::Digest>(&ct->identity)) return *d;
    return std::nullopt;
}

int Executor::CpuLimit() const {
    int limit = cpus_.Limit();
    if (build_cpus_) limit = std::min(limit, build_cpus_->Limit());
    return std::max(1, limit);
}

std::vector<std::string> CxxDriverCandidates(const dsl::Toolchain& t) {
    if (!t.cxx.empty()) return {t.cxx};
    std::string driver = t.kind == "gcc" ? "g++" : "clang++";
    if (t.version.empty()) return {driver};
    return {driver, driver + "-" + t.version};
}

std::variant<Executor::Toolchain, std::string> Executor::discoverToolchain(const dsl::Config& c) {
    std::variant<Toolchain, std::string> result;
    // Reported as a job of its own (ENGINE-006 rule 23), unless the
    // toolchain is given rather than discovered (DIST-001): at the default
    // level only if the drivers ran, rather than a kept discovery being
    // used (IDENT-003).
    std::shared_ptr<Work> discovering;
    bool ran = false;
    const dsl::Toolchain* named = c.CxxToolchain();
    std::string kind = named ? named->kind : std::string();
    if (!named) {
        result = std::format("the configuration \"{}\" names no C/C++ toolchain", c.name);
    } else {
        std::optional<std::variant<ident::ToolchainSpec, std::string>> given;
        if (toolchainLookup_) given = toolchainLookup_(c);
        if (!given) discovering = work("toolchain.discover", c.name);
        // The definition's C driver, if it names one (DSL-023).
        const std::string cc = named->cc;
        // Its C++ driver: the definition's, or the kind's on PATH, of the
        // definition's version, also with that version as a suffix, as
        // g++-13 (DSL-023, DIST-002).
        std::vector<std::string> drivers = CxxDriverCandidates(*named);
        std::string driver = drivers.front();
        std::optional<std::variant<ident::ToolchainSpec, std::string>> spec = given;
        std::optional<std::string> other;  // the version of a toolchain found that doesn't match
        // An installed msvc, found with vswhere on Windows (CXX-009); a
        // worker gives the one the job needs.
        const bool msvc = kind == "msvc";
        if (msvc && !given) {
            std::optional<ident::MsvcMachine> m = msvcMachine_;
#if defined(_WIN32)
            if (!m) m = ident::ThisMachineMsvc();
#endif
            if (m) {
                m->ctx = stop_;
                const auto arch = c.attrs.find("arch");
                // Kept between runs (CXX-009 rule 8, IDENT-003).
                spec = ident::CachedDiscoverMsvc(*m,
                                                 ident::MsvcRequest{named->name, arch == c.attrs.end() ? std::string() : arch->second.Plain(),
                                                                    named->version, named->cl},
                                                 cache_.Dir(), probe_toolchains_, &ran);
            } else {
                spec = std::format("the msvc toolchain \"{}\" is an installed msvc, which Jolt finds only on Windows (CXX-009); a task can provide an "
                                   "msvc toolchain (DSL-016)",
                                   named->name);
            }
        }
        for (std::size_t k = 0; !given && !msvc && k < drivers.size(); ++k) {
            std::variant<ident::ToolchainSpec, std::string> found;
            // In a build that has a Nix environment, its PATH finds the
            // driver, and the driver runs with its variables (CXX-005, DIST-005).
            if (nix_ && nixVariables_) {
                auto exe = findProgram(drivers[k]);
                if (!exe) found = std::format("{}: the compiler isn't found", drivers[k]);
                else found = ident::CachedDiscoverGnuToolchain(kind, absoluteNormal(*exe), &nix_->variables, cc, cache_.Dir(), probe_toolchains_, &ran, stop_);
            } else {
                found = ident::CachedDiscoverGnuToolchain(kind, drivers[k], nullptr, cc, cache_.Dir(), probe_toolchains_, &ran, stop_);
            }
            if (auto* s = std::get_if<ident::ToolchainSpec>(&found); s && !dsl::ToolchainVersionMatches(named->version, s->version)) {
                if (!other) other = std::format("{} is version {}", s->cxx, s->version);
                continue;
            }
            if (!spec || std::holds_alternative<ident::ToolchainSpec>(found)) {
                spec = std::move(found);
                driver = drivers[k];
            }
            if (std::holds_alternative<ident::ToolchainSpec>(*spec)) break;
        }
        if (!given && other && (!spec || std::holds_alternative<std::string>(*spec))) {
            // No toolchain of the machine has its version (DSL-023).
            result = std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but this machine has no {} of that version: {}",
                                 c.name, named->name, named->version, kind, *other);
        } else if (auto* e = std::get_if<std::string>(&*spec); e && msvc) {
            result = std::format("the configuration \"{}\": {}", c.name, *e);
        } else if (auto* e = std::get_if<std::string>(&*spec)) {
            result = std::format("the configuration \"{}\" needs {}: {}", c.name, driver, *e);
        } else {
            Toolchain t;
            t.spec = std::get<ident::ToolchainSpec>(*spec);
            std::variant<ident::Digest, std::string> id;
            if (ident::InNixStore(t.spec.cxx)) {
                // A Nix toolchain: its store paths and variables (CXX-005).
                auto nix = nix_ && nixVariables_ ? ident::DiscoverNixToolchain(t.spec, nix_->variables, cache_.Dir())
                                                 : ident::DiscoverNixToolchain(t.spec, cache_.Dir());
                if (auto* e = std::get_if<std::string>(&nix)) {
                    id = *e;
                } else {
                    t.nix = std::get<ident::NixToolchain>(nix);
                    id = ident::NixToolchainIdentity(t.spec, *t.nix);
                }
            } else {
                id = ident::CachedToolchainIdentity(t.spec, cache_.Dir());
            }
            if (auto* e = std::get_if<std::string>(&id)) {
                result = *e;
            } else {
                t.identity = std::get<ident::Digest>(id);
                std::set<std::string, PathLess> bins;
                for (const auto& p : t.spec.programs) bins.insert(parentPath(p));
                t.bin_dirs.assign(bins.begin(), bins.end());
                result = std::move(t);
            }
        }
    }
    if (discovering) {
        if (ran) discovering->Did();
        // Stopped with the build (ENGINE-003 rule 14); otherwise its error
        // is the job's or the build's (ENGINE-003).
        if (stopped()) discovering->Cancel();
        else if (std::holds_alternative<std::string>(result)) discovering->Fail();
    }
    return result;
}

// ---- an image's root file system (SANDBOX-008)

namespace {

// The PATH container runtimes give a process whose image sets none.
constexpr const char* DefaultImagePath = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

// path inside an image's root file system on this machine.
std::string inside(const oci::RootFs& fs, const std::string& path) { return filepath::Join(fs.rootfs, path).str(); }

// The text without its trailing white space.
std::string trimmed(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

}  // namespace

std::variant<std::shared_ptr<const Executor::Root>, std::monostate, std::string> Executor::rootOf(const RunRequest& req) {
    const RootImage& image = *req.root;
    auto producer = req.producers.find(image.archive.producer);
    if (producer == req.producers.end()) return std::format("{}: the image of its root task \"{}\" has no producing job", req.name, image.task);
    const std::string hex = ident::Hex(producer->second);
    // The image's artifact is there once its job has run or hit; before,
    // the job's fingerprint isn't known (IDENT-001).
    if (!cache_.Contains(hex)) return std::monostate{};
    std::string digest = image.known_digest;
    if (digest.empty()) {
        auto dp = req.producers.find(image.digest.producer);
        if (dp == req.producers.end()) return std::format("{}: the digest of the image of its root task \"{}\" has no producing job", req.name, image.task);
        const std::string dhex = ident::Hex(dp->second);
        if (!cache_.Contains(dhex)) return std::monostate{};
        if (auto e = cache_.Check(dhex, image.digest.text)) return std::format("{}: the image of its root task \"{}\": {}", req.name, image.task, *e);
        auto text = os::ReadFile(slash(cache_.FilesDir(dhex), image.digest.text));
        if (text.second) return std::format("{}: the digest of the image of its root task \"{}\" can't be read", req.name, image.task);
        digest = trimmed(std::string(gopp::asStringView(text.first)));
    }
    // A worker's archive is the artifact's .oci.tar file (DIST-001).
    std::string archive = image.archive.text;
    if (archive.empty()) {
        auto a = cache_.Read(hex, !req.inspect);
        if (auto* e = std::get_if<std::string>(&a)) return std::format("{}: the image of its root task: {}", req.name, *e);
        for (const auto& f : std::get<cache::Artifact>(a).files) {
            if (f.IsFile() && (f.path.ends_with(".oci.tar") || f.path.find(".oci.tar.") != std::string::npos)) archive = f.path;
        }
        if (archive.empty()) return std::format("{}: the artifact {} of its image has no OCI image archive", req.name, hex);
    }
    if (!digest.starts_with("sha256:") || digest.size() != 71) {
        return std::format("{}: the image of its root task \"{}\" has no digest, but \"{}\"", req.name, image.task, digest);
    }
    // The image of the configuration's platform of an index (DOCKER-006).
    const std::string key = image.index ? digest + "@" + image.platform : digest;
    std::shared_ptr<gopp::sync::Mutex> once;
    {
        std::lock_guard lock(rootMu_);
        auto& m = unpacking_[key];
        if (!m) m = std::make_shared<gopp::sync::Mutex>();
        once = m;
    }
    // An index's image is unpacked under the digest of the index's digest
    // and the platform (DOCKER-006).
    const std::string name = oci::HexPart(image.index ? oci::DigestOf(key) : digest);
    const std::string dir = cache_.RootDir(name);
    // The root is in use while the returned pointer lives, so that neither
    // eviction nor jolt clean removes it meanwhile (CACHE-001, ENGINE-012);
    // one removed before is unpacked again.
    bool placed = false;
    for (int attempt = 0;; ++attempt) {
        if (auto use = cache_.UseRoot(name)) {
            std::shared_ptr<const Root> known;
            {
                std::lock_guard lock(rootMu_);
                if (auto it = roots_.find(key); it != roots_.end()) known = it->second;
            }
            if (!known) {
                auto fs = oci::ReadRootFs(dir, digest);
                if (auto* e = std::get_if<std::string>(&fs)) return std::format("{}: the image of its root task \"{}\": {}", req.name, image.task, *e);
                auto r = std::make_shared<Root>();
                r->fs = std::get<oci::RootFs>(std::move(fs));
                r->path = DefaultImagePath;
                for (const auto& [k, v] : r->fs.env) {
                    if (k == "PATH") r->path = v;
                }
                std::lock_guard lock(rootMu_);
                roots_[key] = r;
                known = r;
            }
            // A root unpacked here makes room for itself, as a stored
            // artifact does (CACHE-001); this one is in use.
            if (placed) cache_.EvictToLimit();
            struct InUse {
                std::shared_ptr<const Root> root;
                std::shared_ptr<void> use;
            };
            auto u = std::make_shared<InUse>(InUse{known, std::move(use)});
            return std::shared_ptr<const Root>(u, u->root.get());
        }
        if (attempt == 2) return std::format("{}: can't place the image of its root task \"{}\" at {}", req.name, image.task, dir);
        // One unpacking per image in this process; another process's is in
        // place once its directory is renamed into place.
        std::lock_guard one(*once);
        if (isDirectory(dir)) continue;
        // Reported as a job of its own (ENGINE-006 rule 23), which failed
        // unless the image is placed; its error is the job's.
        auto unpacking = work("image.unpack", std::format("{} of {}", digest, image.task));
        unpacking->Did();
        struct Unplaced {
            Work& w;
            bool placed = false;
            ~Unplaced() {
                if (!placed) w.Fail();
            }
        } unplaced{*unpacking};
        if (auto e = cache_.Check(hex, archive)) return std::format("{}: the image of its root task \"{}\": {}", req.name, image.task, *e);
        // Unpacked beside the cache's other partial data, which is removed
        // if this process dies (CACHE-001), then renamed into place.
        const std::string tmp = slash(slash(cache_.Dir(), "tmp"), std::format("{}-root-{}", os::Getpid(), randomSuffix()));
        struct Cleanup {
            std::string p;
            ~Cleanup() { os::RemoveAll(p); }
        } cleanup{tmp};
        auto unpacked = oci::UnpackRootFs(slash(cache_.FilesDir(hex), archive), digest, slash(tmp, "root"), slash(tmp, "scratch"), image.platform);
        if (auto* e = std::get_if<std::string>(&unpacked)) return std::format("{}: the image of its root task \"{}\": {}", req.name, image.task, *e);
        if (auto e = cache_.PlaceRoot(name, slash(tmp, "root"))) {
            return std::format("{}: can't place the image of its root task \"{}\" at {}", req.name, image.task, dir);
        }
        placed = true;
        unplaced.placed = true;
    }
}

std::optional<std::string> Executor::inRoot(const Root& r, const std::string& name) const {
    if (name.find('/') != std::string::npos) {
        if (isRegular(inside(r.fs, name))) return normal(name);
        return std::nullopt;
    }
    for (std::size_t k = 0; k <= r.path.size();) {
        std::size_t colon = r.path.find(':', k);
        if (colon == std::string::npos) colon = r.path.size();
        if (colon > k) {
            const std::string cand = normal(filepath::Join(r.path.substr(k, colon - k), name).str());
            if (cand.starts_with("/") && isRegular(inside(r.fs, cand))) return cand;
        }
        k = colon + 1;
    }
    return std::nullopt;
}

std::optional<std::string> Executor::resolvedInRoot(const Root& r, const std::string& path) {
    const std::string base = canonical(r.fs.rootfs);
    const std::string real = canonical(inside(r.fs, path));
    if (base.empty() || real.empty()) return std::nullopt;
    if (real == base) return std::string("/");
    if (!real.starts_with(base + "/")) return std::nullopt;
    return real.substr(base.size());
}

ident::Digest Executor::rootIdentity(const Root& r, const std::string& path) {
    ident::Hasher h;
    ident::Encoder e(h);
    e.Field("root-file");
    e.String(r.fs.digest);
    e.String(path);
    return h.Final();
}

std::vector<std::pair<std::string, std::string>> Executor::rootEnvironment(const Root& r, const std::string& home, const std::string& tmp) {
    std::vector<std::pair<std::string, std::string>> env;
    bool lang = false, tz = false, pyc = false;
    for (const auto& [k, v] : r.fs.env) {
        if (k == "HOME" || k == "TMPDIR" || k == "TEMP" || k == "TMP" || k == "USER" || k == "LOGNAME" || k == "PATH") continue;
        if (std::any_of(env.begin(), env.end(), [&](const auto& kv) { return kv.first == k; })) continue;
        lang = lang || k == "LANG";
        tz = tz || k == "TZ";
        pyc = pyc || k == "PYTHONDONTWRITEBYTECODE";
        env.emplace_back(k, v);
    }
    env.insert(env.begin(), {"PATH", r.path});
    for (const auto& kv : std::vector<std::pair<std::string, std::string>>{
             {"HOME", home}, {"TMPDIR", tmp}, {"TEMP", tmp}, {"TMP", tmp}, {"USER", "jolt"}, {"LOGNAME", "jolt"}}) {
        env.push_back(kv);
    }
    if (!lang) env.emplace_back("LANG", "C.UTF-8");
    if (!tz) env.emplace_back("TZ", "UTC");
    // A Python program can't write bytecode next to the image's read-only
    // modules, and trying is a violation (SANDBOX-008, SANDBOX-001 rule 9).
    if (!pyc) env.emplace_back("PYTHONDONTWRITEBYTECODE", "1");
    return env;
}

std::variant<std::string, std::string> Executor::runInRoot(const Root& r, const std::vector<std::string>& argv,
                                                          const std::vector<std::pair<std::string, std::string>>& env) {
    using Out = std::variant<std::string, std::string>;
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("root-{}", randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"tmp", "home", "scratch"});
    if (auto* e = std::get_if<std::string>(&stageMade)) return Out(std::in_place_index<1>, std::format("can't create {}: {}", stage, *e));
    // Held while the command runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    sandbox::Spec spec;
    spec.argv = argv;
    spec.root = r.fs.rootfs;
    // Its home and temp directories at their fixed paths (SANDBOX-001 rule 18).
    spec.env = rootEnvironment(r, "/jolt/home", "/jolt/tmp");
    for (const auto& kv : env) {
        std::erase_if(spec.env, [&](const auto& x) { return x.first == kv.first; });
        spec.env.push_back(kv);
    }
    spec.cwd = "/";
    spec.tmp = slash(stage, "tmp");
    spec.home = slash(stage, "home");
    spec.tmp_at = "/jolt/tmp";
    spec.home_at = "/jolt/home";
    spec.scratch = slash(stage, "scratch");
    spec.timeout = std::chrono::seconds(60);
    spec.detect = audit_;  // SANDBOX-011
    sandbox::Result res = sandbox::Run(spec);
    std::string cmd;
    for (const auto& a : argv) cmd += (cmd.empty() ? "" : " ") + a;
    if (!res.violations.empty()) return Out(std::in_place_index<1>, std::format("{}: {}", cmd, sandbox::ViolationsText(res.violations)));
    if (res.error) return Out(std::in_place_index<1>, std::format("{}: {}", cmd, *res.error));
    if (res.exit_code != 0) return Out(std::in_place_index<1>, std::format("{} exited with code {}: {}", cmd, res.exit_code, trimmed(res.output)));
    return Out(std::in_place_index<0>, res.output);
}

std::variant<Executor::Toolchain, std::string> Executor::rootToolchain(const dsl::Config& c, const Root& r, const RootDrivers* given) {
    std::string key = c.name + "\n" + r.fs.digest;
    if (given) key += std::format("\n{}\n{}\n{}\n{}", given->kind, given->cxx, given->cc, given->ar);
    {
        std::lock_guard lock(mu_);
        if (auto it = rootToolchains_.find(key); it != rootToolchains_.end()) return it->second;
    }
    std::lock_guard discovering(discoverMu_);
    {
        std::lock_guard lock(mu_);
        if (auto it = rootToolchains_.find(key); it != rootToolchains_.end()) return it->second;
    }
    // Reported as a job of its own, which runs the image's drivers
    // (ENGINE-006 rule 23); its error is the job's.
    auto discovery = work("toolchain.discover", std::format("{} in {}", c.name, r.fs.digest));
    discovery->Did();
    auto discover = [&]() -> std::variant<Toolchain, std::string> {
        const std::string where = std::format("the image {} of the configuration \"{}\"", r.fs.digest, c.name);
        Toolchain t;
        const dsl::Toolchain* named = nullptr;
        if (given) {
            // On a worker, the drivers the client found, as they are
            // (JobDescription.root_toolchain).
            t.spec.kind = given->kind;
            for (auto [path, to] : {std::pair{&given->cxx, &t.spec.cxx}, std::pair{&given->cc, &t.spec.cc}, std::pair{&given->ar, &t.spec.ar}}) {
                if (!path->starts_with("/") || !isRegular(inside(r.fs, *path))) return std::format("{} has no {}", where, *path);
                *to = *path;
            }
        } else {
            named = c.CxxToolchain();
            if (!named) return std::format("the configuration \"{}\" names no C/C++ toolchain", c.name);
            if (named->kind != "gcc" && named->kind != "clang") {
                return std::format("the configuration \"{}\" names a {} toolchain, which isn't found inside an image", c.name, named->kind);
            }
            // Its drivers: the definition's paths inside the image, or found
            // on the image's PATH (DSL-023).
            std::optional<std::string> cxx;
            std::string tried;
            for (const auto& d : CxxDriverCandidates(*named)) {
                tried += (tried.empty() ? "" : " or ") + d;
                if ((cxx = inRoot(r, d))) break;
            }
            if (!cxx) return std::format("{} has no {}", where, tried);
            std::string ccName = named->cc;
            if (ccName.empty()) {
                ccName = slash(parentPath(*cxx), fileName(*cxx));
                for (auto [from, to] : {std::pair{"clang++", "clang"}, std::pair{"g++", "gcc"}}) {
                    if (auto at = ccName.rfind(from); at != std::string::npos && at > ccName.rfind('/')) {
                        ccName.replace(at, std::strlen(from), to);
                        break;
                    }
                }
            }
            auto cc = inRoot(r, ccName);
            if (!cc) return std::format("{} has no C compiler {}", where, ccName);
            auto ar = inRoot(r, "ar");
            if (!ar) return std::format("{} has no archiver ar on its PATH {}", where, r.path);
            t.spec.kind = named->kind;
            t.spec.cxx = *cxx;
            t.spec.cc = *cc;
            t.spec.ar = *ar;
        }
        const std::string cxx = t.spec.cxx;
        auto version = runInRoot(r, {cxx, t.spec.kind == "gcc" ? "-dumpfullversion" : "-dumpversion"});
        if (version.index() == 1) return std::format("{}: can't ask {} for its version: {}", where, cxx, std::get<1>(version));
        t.spec.version = trimmed(std::get<0>(version));
        if (named && !dsl::ToolchainVersionMatches(named->version, t.spec.version)) {
            return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but {} has {} of version {}", c.name, named->name,
                               named->version, where, cxx, t.spec.version);
        }
        // Its search directories and target, which system libraries are
        // found in (DSL-018); its include directories.
        auto dirs = runInRoot(r, {cxx, "-print-search-dirs"});
        if (dirs.index() == 1) return std::format("{}: can't ask {} for its search directories: {}", where, cxx, std::get<1>(dirs));
        std::istringstream lines(std::get<0>(dirs));
        for (std::string line; std::getline(lines, line);) {
            std::vector<std::string>* to = nullptr;
            std::string rest;
            if (line.starts_with("programs: ")) to = &t.spec.program_dirs, rest = line.substr(10);
            if (line.starts_with("libraries: ")) to = &t.spec.library_dirs, rest = line.substr(11);
            if (!to) continue;
            if (rest.starts_with("=")) rest.erase(0, 1);
            for (std::size_t a = 0; a <= rest.size();) {
                std::size_t colon = rest.find(':', a);
                if (colon == std::string::npos) colon = rest.size();
                if (colon > a) to->push_back(normal(rest.substr(a, colon - a)));
                a = colon + 1;
            }
        }
        // The C++ driver's include directories, and the C driver's, asked
        // for separately (IDE-002 rule 7).
        for (const bool c : {false, true}) {
            const std::string& driver = c ? t.spec.cc : cxx;
            auto v = runInRoot(r, {driver, "-E", "-v", "-x", c ? "c" : "c++", "/dev/null", "-o", "/dev/null"});
            if (v.index() == 1) return std::format("{}: can't ask {} for its include directories: {}", where, driver, std::get<1>(v));
            bool in = false;
            std::istringstream vl(std::get<0>(v));
            for (std::string line; std::getline(vl, line);) {
                if (line.starts_with("Target: ") && !c) t.spec.target = trimmed(line.substr(8));
                if (line.starts_with("#include <...> search starts here:")) in = true;
                else if (line.starts_with("End of search list.")) in = false;
                else if (in) {
                    std::string dir = line;
                    while (!dir.empty() && dir.front() == ' ') dir.erase(0, 1);
                    (c ? t.spec.c_include_dirs : t.spec.include_dirs).push_back(normal(trimmed(dir)));
                }
            }
        }
        // The objcopy that splits debug information (CXX-015), on the
        // image's PATH, also with the target as a prefix; llvm-objcopy for
        // clang. None is an error only for a task that splits.
        {
            std::vector<std::string> names;
            if (t.spec.kind == "clang") names.push_back("llvm-objcopy");
            else {
                if (!t.spec.target.empty()) names.push_back(t.spec.target + "-objcopy");
                names.push_back("objcopy");
            }
            for (const auto& n : names) {
                if (auto o = inRoot(r, n)) {
                    t.spec.objcopy = *o;
                    break;
                }
            }
        }
        // The resource compiler (CXX-017), on the image's PATH: windres,
        // also with the target as a prefix, or llvm-rc for clang.
        {
            std::vector<std::string> names;
            if (t.spec.kind == "clang") names.push_back("llvm-rc");
            else {
                if (!t.spec.target.empty()) names.push_back(t.spec.target + "-windres");
                names.push_back("windres");
            }
            for (const auto& n : names) {
                if (auto o = inRoot(r, n)) {
                    t.spec.rc = *o;
                    break;
                }
            }
        }
        // Its identity: the image's digest with its drivers' paths and
        // version; their contents aren't hashed (SANDBOX-008).
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("root-toolchain");
        e.String(r.fs.digest);
        e.String(t.spec.kind);
        e.String(t.spec.cxx);
        e.String(t.spec.cc);
        e.String(t.spec.ar);
        e.String(t.spec.version);
        t.identity = h.Final();
        return t;
    };
    auto result = discover();
    if (std::holds_alternative<std::string>(result)) discovery->Fail();
    std::lock_guard lock(mu_);
    rootToolchains_.emplace(key, result);
    return result;
}

std::variant<ident::GoToolchain, std::string> Executor::rootGoToolchain(const dsl::Config& c, const Root& r) {
    const std::string key = c.name + "\n" + r.fs.digest;
    std::lock_guard discovering(goMu_);
    if (auto it = rootGoToolchains_.find(key); it != rootGoToolchains_.end()) return it->second;
    // Reported as a job of its own, which runs the image's drivers
    // (ENGINE-006 rule 23); its error is the job's.
    auto discovery = work("toolchain.discover", std::format("{} go in {}", c.name, r.fs.digest));
    discovery->Did();
    auto discover = [&]() -> std::variant<ident::GoToolchain, std::string> {
        // The definition the configuration names; a worker's configuration
        // names none, and finds the client's go by the image (DIST-001).
        const dsl::Toolchain* named = c.GoToolchain();
        const std::string where = std::format("the image {} of the configuration \"{}\"", r.fs.digest, c.name);
        auto found = inRoot(r, "go");
        if (!found) return std::format("{} has no go on its PATH {}", where, r.path);
        auto exe = resolvedInRoot(r, *found);
        if (!exe) return std::format("{}: {} can't be resolved inside the image", where, *found);
        // As GO-001 asks it, without the user's go env -w settings.
        auto out = runInRoot(r, {*exe, "env", "GOROOT", "GOVERSION"}, {{"GOENV", "off"}, {"GOTOOLCHAIN", "local"}});
        if (out.index() == 1) return std::format("{}: can't ask {} for its GOROOT and version: {}", where, *exe, std::get<1>(out));
        std::istringstream lines(std::get<0>(out));
        std::string goroot, goversion;
        std::getline(lines, goroot);
        std::getline(lines, goversion);
        goroot = trimmed(goroot);
        if (goroot.empty() || !goversion.starts_with("go")) {
            return std::format("{}: {} env GOROOT GOVERSION printed \"{}\", not a GOROOT and a version", where, *exe, trimmed(std::get<0>(out)));
        }
        ident::GoToolchain g;
        g.exe = *exe;
        g.goroot = normal(goroot);
        g.version = ident::GoVersion(goversion);
        if (named && !dsl::ToolchainVersionMatches(named->version, g.version)) {
            return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but {} has {} of version {}", c.name, named->name,
                               named->version, where, g.exe, g.version);
        }
        // Its identity: the image's digest with go's path, GOROOT and
        // version; GOROOT's files aren't hashed (SANDBOX-008).
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("root-go-toolchain");
        e.String(r.fs.digest);
        e.String(g.exe);
        e.String(g.goroot);
        e.String(g.version);
        g.identity = h.Final();
        return g;
    };
    auto found = discover();
    if (found.index() == 1) discovery->Fail();
    return rootGoToolchains_.emplace(key, std::move(found)).first->second;
}

std::variant<ident::RustToolchain, std::string> Executor::rootRustToolchain(const dsl::Config& c, const Root& r) {
    const std::string key = c.name + "\n" + r.fs.digest;
    std::lock_guard discovering(rustMu_);
    if (auto it = rootRustToolchains_.find(key); it != rootRustToolchains_.end()) return it->second;
    // Reported as a job of its own, which runs the image's drivers
    // (ENGINE-006 rule 23); its error is the job's.
    auto discovery = work("toolchain.discover", std::format("{} rust in {}", c.name, r.fs.digest));
    discovery->Did();
    auto discover = [&]() -> std::variant<ident::RustToolchain, std::string> {
        // The definition the configuration names; a worker's configuration
        // names none, and finds the client's rust by the image (DIST-001).
        const dsl::Toolchain* named = c.RustToolchain();
        const std::string where = std::format("the image {} of the configuration \"{}\"", r.fs.digest, c.name);
        auto rustc = inRoot(r, "rustc");
        if (!rustc) return std::format("{} has no rustc on its PATH {}", where, r.path);
        auto cargo = inRoot(r, "cargo");
        if (!cargo) return std::format("{} has no cargo on its PATH {}", where, r.path);
        auto vv = runInRoot(r, {*rustc, "-vV"});
        if (vv.index() == 1) return std::format("{}: can't ask {} for its version: {}", where, *rustc, std::get<1>(vv));
        ident::RustInfo info = ident::ParseRustcVersion(std::get<0>(vv));
        if (info.version.empty() || info.host.empty()) {
            return std::format("{}: {} -vV printed \"{}\", not a release and a host", where, *rustc, trimmed(std::get<0>(vv)));
        }
        auto sr = runInRoot(r, {*rustc, "--print", "sysroot"});
        if (sr.index() == 1) return std::format("{}: can't ask {} for its sysroot: {}", where, *rustc, std::get<1>(sr));
        // Its last line: a rustup proxy may say more before it.
        std::string printed = trimmed(std::get<0>(sr));
        printed = printed.substr(printed.rfind('\n') == std::string::npos ? 0 : printed.rfind('\n') + 1);
        auto sysroot = printed.starts_with("/") ? resolvedInRoot(r, printed) : std::nullopt;
        if (!sysroot) return std::format("{}: the sysroot \"{}\" of {} isn't in the image", where, printed, *rustc);
        ident::RustToolchain t;
        t.version = info.version;
        t.host = info.host;
        t.sysroot = *sysroot;
        // The programs found, their links followed inside the image; for
        // rustup's proxies, those of the sysroot (RUST-001).
        for (auto [name, found, to] : {std::tuple{"rustc", &*rustc, &t.rustc}, std::tuple{"cargo", &*cargo, &t.cargo}}) {
            auto real = resolvedInRoot(r, *found);
            if (!real) return std::format("{}: {} can't be resolved inside the image", where, *found);
            const std::string own = slash(slash(t.sysroot, "bin"), name);
            const std::string base = fileName(*real);
            if ((base == "rustup" || base == "rustup-init") && isRegular(inside(r.fs, own))) {
                auto o = resolvedInRoot(r, own);
                if (!o) return std::format("{}: {} can't be resolved inside the image", where, own);
                real = o;
            }
            *to = *real;
        }
        if (named && !dsl::ToolchainVersionMatches(named->version, t.version)) {
            return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but {} has {} of version {}", c.name, named->name,
                               named->version, where, t.rustc, t.version);
        }
        // Its identity: the image's digest with its programs' paths, its
        // sysroot, version and host; the sysroot's files aren't hashed
        // (SANDBOX-008).
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("root-rust-toolchain");
        e.String(r.fs.digest);
        e.String(t.rustc);
        e.String(t.cargo);
        e.String(t.sysroot);
        e.String(t.version);
        e.String(t.host);
        t.identity = h.Final();
        return t;
    };
    auto found = discover();
    if (found.index() == 1) discovery->Fail();
    return rootRustToolchains_.emplace(key, std::move(found)).first->second;
}

std::variant<ident::ZigToolchain, std::string> Executor::rootZigToolchain(const dsl::Config& c, const Root& r) {
    const std::string key = c.name + "\n" + r.fs.digest;
    std::lock_guard discovering(zigMu_);
    if (auto it = rootZigToolchains_.find(key); it != rootZigToolchains_.end()) return it->second;
    // Reported as a job of its own, which runs the image's zig (ENGINE-006
    // rule 23); its error is the job's.
    auto discovery = work("toolchain.discover", std::format("{} zig in {}", c.name, r.fs.digest));
    discovery->Did();
    auto discover = [&]() -> std::variant<ident::ZigToolchain, std::string> {
        // The definition the configuration names; a worker's configuration
        // names none, and finds the client's zig by the image (DIST-001).
        const dsl::Toolchain* named = c.ZigToolchain();
        const std::string where = std::format("the image {} of the configuration \"{}\"", r.fs.digest, c.name);
        auto found = inRoot(r, "zig");
        if (!found) return std::format("{} has no zig on its PATH {}", where, r.path);
        auto exe = resolvedInRoot(r, *found);
        if (!exe) return std::format("{}: {} can't be resolved inside the image", where, *found);
        auto out = runInRoot(r, {*exe, "version"});
        if (out.index() == 1) return std::format("{}: can't ask {} for its version: {}", where, *exe, std::get<1>(out));
        ident::ZigToolchain z;
        z.exe = *exe;
        z.version = trimmed(std::get<0>(out));
        if (z.version.empty() || !std::isdigit(static_cast<unsigned char>(z.version[0])) || z.version.find_first_of(" \n") != std::string::npos) {
            return std::format("{}: {} version printed \"{}\", not a version", where, *exe, z.version);
        }
        if (named && !dsl::ToolchainVersionMatches(named->version, z.version)) {
            return std::format("the configuration \"{}\" names the toolchain \"{}\" of version {}, but {} has {} of version {}", c.name, named->name,
                               named->version, where, z.exe, z.version);
        }
        // Its identity: the image's digest with zig's path and version; its
        // files aren't hashed (SANDBOX-008, ZIG-001 rule 12).
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("root-zig-toolchain");
        e.String(r.fs.digest);
        e.String(z.exe);
        e.String(z.version);
        z.identity = h.Final();
        return z;
    };
    auto found = discover();
    if (found.index() == 1) discovery->Fail();
    return rootZigToolchains_.emplace(key, std::move(found)).first->second;
}

namespace {

// A dirs entry that is absolute, or relative to the program's directory.
bool besideExecutable(const std::string& entry) { return entry.starts_with("./") || entry.starts_with("../"); }

// The dirs entries of a host program's definition for a configuration
// (DSL-015), switch applied (DSL-013).
std::variant<std::vector<std::string>, std::string> hostDirEntries(const dsl::HostDef& def, const dsl::Config& c) {
    std::vector<std::string> out;
    if (!def.stmt || !def.stmt->body) return out;
    dsl::EvalContext ctx(def.file);
    ctx.config = &c;
    std::function<std::optional<std::string>(const std::vector<dsl::Stmt>&)> walk = [&](const std::vector<dsl::Stmt>& stmts) -> std::optional<std::string> {
        for (const auto& s : stmts) {
            if (s.kind == dsl::Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "dirs") {
                auto v = dsl::Evaluate(*s.value, dsl::Scope(), ctx, dsl::ValueType::ListOf(dsl::ValueType::Of(dsl::ValueType::Kind::string)));
                if (auto* e = std::get_if<dsl::EvalError>(&v)) return e->String();
                for (const auto& d : std::get<dsl::Value>(v).items) {
                    std::string entry = d.Plain();
                    if (!filepath::IsAbs(entry) && !besideExecutable(entry)) {
                        return std::format("{}:{}:{}: \"{}\" isn't an absolute directory, or one relative to the program's, as \"../share\"", def.file,
                                           s.value->pos.line, s.value->pos.col, entry);
                    }
                    out.push_back(entry);
                }
            } else if (s.kind == dsl::Stmt::Kind::switch_) {
                auto m = dsl::MatchSwitch(s, dsl::Scope(), ctx);  // DSL-013
                if (auto* e = std::get_if<dsl::EvalError>(&m)) return e->String();
                if (const dsl::Body* b = std::get<const dsl::Body*>(m)) {
                    if (auto e = walk(b->stmts)) return e;
                }
            }
        }
        return std::nullopt;
    };
    if (auto e = walk(def.stmt->body->stmts)) return *e;
    return out;
}

}  // namespace

std::optional<std::string> Executor::findProgram(const std::string& name) const {
    if (nix_ && nixVariables_) return ident::FindOnPath(name, nix_->Variable("PATH").value_or(""));
    return onPath(name);
}

std::optional<std::variant<ident::Digest, ident::StorePathFile>> Executor::identify(const std::string& file) {
    if (nix_) {
        if (auto in = nix_->Identify(file)) return *in;  // its contents aren't hashed (IDENT-INV-001)
    }
    auto hash = index_.Hash(file);
    if (!hash) return std::nullopt;
    return *hash;
}

ident::IndexStats Executor::CompleteIndex() {
    // One CPU of the machine's limit and of the build's -j per hashing
    // thread, taken without waiting (ENGINE-005 rule 14).
    class Cpus : public ident::IndexCpus {
    public:
        Cpus(CpuSlots& machine, BuildCpus* build) : machine_(machine), build_(build) {}
        bool TryTake() override {
            std::optional<BuildCpuGrant> mine;
            if (build_) {
                mine = build_->TryAcquire();
                if (!mine) return false;
            }
            auto g = machine_.TryAcquire();
            if (!g) return false;  // the build's CPU goes back with mine
            if (mine) g->Hold(std::move(*mine));
            std::lock_guard lock(mu_);
            held_.push_back(std::move(*g));
            return true;
        }
        void GiveBack() override {
            std::lock_guard lock(mu_);
            held_.clear();
        }

    private:
        CpuSlots& machine_;
        BuildCpus* build_;
        gopp::sync::Mutex mu_;
        std::vector<CpuGrant> held_;
    } cpus(cpus_, build_cpus_.get());
    return index_.Complete(&cpus);
}

std::optional<std::string> Executor::pkgConfigPath() const {
    if (nix_ && nixVariables_) return nix_->Variable("PKG_CONFIG_PATH");
    if (auto [p, set] = os::LookupEnv("PKG_CONFIG_PATH"); set) return p.str();
    return std::nullopt;
}

std::variant<std::vector<std::string>, std::string> Executor::HostDirs(const std::string& workspace, const std::string& name, const dsl::Config& c) {
    auto def = hosts_(workspace, name);
    if (!def) return std::format("there is no host program named \"host.{}\"", name);
    if (def->file.starts_with("<builtin>/")) return std::vector<std::string>{};  // the worker has its definition
    if (def->evaluated_dirs) return *def->evaluated_dirs;
    return hostDirEntries(*def, c);
}

std::variant<Executor::Host, std::string> Executor::host(const std::string& workspace, const std::string& name, const dsl::Config& c) {
    // What finding it depends on: its definition, by workspace and name; the
    // configuration its dirs may depend on (DSL-013); and the PATH it is
    // found on. Found once per build: every job of the build that uses it
    // gets the same program, hash and dirs.
    std::string key = workspace + "\n" + name + "\n" + toolchainKey(c);
    for (const auto& [attr, v] : c.attrs) key += "\n" + attr + "=" + v.String();
    key += "\nPATH=";
    if (nix_ && nixVariables_) key += nix_->Variable("PATH").value_or("");
    else key += os::Getenv("PATH").str();
    {
        std::lock_guard lock(hostsMu_);
        if (auto it = hostsFound_.find(key); it != hostsFound_.end()) return it->second;
    }
    auto h = findHost(workspace, name, c);
    if (auto* found = std::get_if<Host>(&h)) {
        std::lock_guard lock(hostsMu_);
        hostsFound_.emplace(std::move(key), *found);
    }
    return h;
}

std::variant<Executor::Host, std::string> Executor::findHost(const std::string& workspace, const std::string& name, const dsl::Config& c) {
    auto def = hosts_(workspace, name);
    if (!def) return std::format("there is no host program named \"host.{}\"", name);
    Host h;
    auto exe = findProgram(name);
    if (!exe) return std::format("the host program \"{}\" isn't on the PATH of {}", name, machineName());
    // Under the name it was found by, not the file it links to: a multi-call
    // program, such as coreutils, acts by its name (DSL-015). Its hash is
    // that of the file it resolves to; inside the build's Nix environment,
    // that file's store path and its path there (DIST-005).
    h.exe = absoluteNormal(*exe);
    auto id = identify(h.exe);
    if (!id) return std::format("{}: can't read the host program", h.exe);
    if (auto* d = std::get_if<ident::Digest>(&*id)) h.hash = *d;
    else h.store = std::get<ident::StorePathFile>(*id);
    // Its dirs, which may depend on the configuration (DSL-015): as a
    // client evaluated them for a cluster job (DIST-001), or from its
    // definition.
    std::vector<std::string> entries;
    if (def->evaluated_dirs) {
        entries = *def->evaluated_dirs;
        for (const auto& entry : entries) {
            if (!filepath::IsAbs(entry) && !besideExecutable(entry)) {
                return std::format("the dirs entry \"{}\" of host.{} isn't an absolute directory, or one relative to the program's", entry, name);
            }
        }
    } else {
        auto e = hostDirEntries(*def, c);
        if (auto* err = std::get_if<std::string>(&e)) return *err;
        entries = std::get<std::vector<std::string>>(std::move(e));
    }
    for (const auto& entry : entries) {
        std::string dir = entry;
        // Relative to the directory of the file the program resolves to;
        // the last part may hold * (DSL-015).
        if (besideExecutable(entry)) dir = normal(slash(parentPath(canonical(h.exe)), entry));
        std::string last = fileName(dir);
        if (last.find('*') != std::string::npos) {
            std::vector<std::string> found;
            const std::string parent = parentPath(dir);
            auto [list, lerr] = os::ReadDir(parent);
            for (const auto& e : list) {
                std::string p = slash(parent, e->Name().str());
                if (isDirectory(p) && dsl::GlobMatch(last, e->Name().str())) found.push_back(p);
            }
            if (found.empty()) return std::format("no directory matches \"{}\" of host.{} on {}", dir, name, machineName());
            std::sort(found.begin(), found.end());
            for (auto& f : found) h.dirs.push_back(f);
            continue;
        }
        if (!isDirectory(dir)) return std::format("the directory \"{}\" of host.{} doesn't exist on {}", dir, name, machineName());
        h.dirs.push_back(dir);
    }
    // The interpreter its #! line names, which its jobs may read and run,
    // with that interpreter's library directories (MESON-001).
    if (builtin::RunsThroughInterpreter(name, def->file)) {
        auto [data, rerr] = os::ReadFile(canonical(h.exe));
        std::string_view text = rerr ? std::string_view() : gopp::asStringView(data);
        std::string line(text.substr(0, text.find('\n')));
        std::vector<std::string> words;
        if (line.starts_with("#!")) {
            std::istringstream in(line.substr(2));
            for (std::string w; in >> w;) words.push_back(w);
        }
        if (!words.empty()) {
            std::vector<std::string> exes = {words[0]};
            std::string interpreter = words[0];
            // #!/usr/bin/env python3: env, and the program it finds on PATH.
            if (fileName(interpreter) == "env") {
                auto prog = std::find_if(words.begin() + 1, words.end(), [](const std::string& w) { return !w.starts_with("-"); });
                if (prog != words.end()) {
                    auto found = findProgram(*prog);
                    if (!found) return std::format("the interpreter \"{}\" of host.{} isn't on the PATH of {}", *prog, name, machineName());
                    interpreter = absoluteNormal(*found);
                    exes.push_back(interpreter);
                }
            }
            for (const auto& x : exes) {
                auto xh = identify(x);
                if (!xh) return std::format("the interpreter {} of host.{} isn't on {}", x, name, machineName());
                h.interpreters.emplace_back(x, *xh);
            }
            h.interpreter = interpreter;
            // Its library directories: lib/<name>* beside the directory of
            // the file it resolves to, as lib/python3.13 for python3.13.
            std::string real = canonical(interpreter);
            std::string stem = fileName(real);
            while (!stem.empty() && (std::isdigit(static_cast<unsigned char>(stem.back())) || stem.back() == '.')) stem.pop_back();
            std::vector<std::string> found;
            const std::string lib = slash(parentPath(parentPath(real)), "lib");
            auto [list, lerr] = os::ReadDir(lib);
            for (const auto& e : list) {
                std::string p = slash(lib, e->Name().str());
                if (isDirectory(p) && !stem.empty() && e->Name().starts_with(stem)) found.push_back(p);
            }
            std::sort(found.begin(), found.end());
            for (auto& d : found) h.dirs.push_back(d);
        }
    }
    return h;
}

// The dynamic loader and the shared libraries an executable loads
// (SANDBOX-001), once per executable.
std::vector<std::string> Executor::sharedLibraries(const std::string& exe) {
    {
        std::lock_guard lock(mu_);
        if (auto it = libs_.find(exe); it != libs_.end()) return it->second;
    }
    std::vector<std::string> out = ident::SharedLibraries(exe);
    std::lock_guard lock(mu_);
    libs_[exe] = out;
    return out;
}

// The file the toolchain's linker uses for -l<name>: lib<name>.so, or
// lib<name>.a if there is no shared library (DSL-018).
std::optional<std::string> Executor::syslibFile(const Toolchain& t, const std::string& name) {
    std::string key = t.spec.cxx + "\n" + name;
    {
        std::lock_guard lock(mu_);
        if (auto it = syslibFiles_.find(key); it != syslibFiles_.end()) return it->second;
    }
    std::optional<std::string> found;
    for (const char* ext : {".so", ".a"}) {
        if (auto p = ident::FindLibraryFile(t.spec, "lib" + name + ext)) {
            found = *p;
            break;
        }
    }
    // With a Nix toolchain, also the -L directories of NIX_LDFLAGS (DSL-018, CXX-005).
    if (!found && t.nix) {
        for (const auto& dir : ident::NixLibraryDirs(*t.nix)) {
            for (const char* ext : {".so", ".a"}) {
                std::string p = slash(dir, "lib" + name + ext);
                if (!found && isRegular(p)) found = normal(p);
            }
            if (found) break;
        }
    }
    std::lock_guard lock(mu_);
    syslibFiles_[key] = found;
    return found;
}

// The coverage tools of a gcc or clang toolchain (COVERAGE-001 rule 4):
// gcc's gcov, the one in the directory of its cc driver (as named, or the
// file it resolves to) with the same version, or, for a Nix toolchain, in
// a store path of its closure; clang's llvm-profdata and llvm-cov in the
// directory of its clang driver. A tool it doesn't have is empty, with why
// in missing.
static CoverageTools findCoverageTools(const ident::ToolchainSpec& spec, const std::vector<std::string>& storePaths) {
    CoverageTools out;
    const std::string cc = spec.cc.empty() ? spec.cxx : spec.cc;
    std::vector<std::string> dirs;
    auto addDir = [&](const std::string& d) {
        if (!d.empty() && std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
    };
    addDir(filepath::Dir(cc).str());
    if (std::string c = canonical(cc); !c.empty()) addDir(filepath::Dir(c).str());
    // A tool's name as the driver's: gcc-16 gives gcov-16, clang-21
    // llvm-profdata-21.
    auto named = [&](const std::string& from, const std::string& to) {
        std::vector<std::string> names;
        for (const std::string& d : {filepath::Base(cc).str(), filepath::Base(canonical(cc)).str()}) {
            if (auto at = d.find(from); at != std::string::npos) {
                std::string n = d;
                n.replace(at, from.size(), to);
                if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
            }
        }
        if (std::find(names.begin(), names.end(), to) == names.end()) names.push_back(to);
        return names;
    };
    auto findIn = [&](const std::vector<std::string>& in, const std::vector<std::string>& names,
                      const std::function<bool(const std::string&)>& ok) -> std::string {
        for (const auto& d : in) {
            for (const auto& n : names) {
                const std::string p = slash(d, n);
                if (isRegular(p) && (!ok || ok(p))) return p;
            }
        }
        return {};
    };
    if (spec.kind == "gcc") {
        auto sameVersion = [&](const std::string& gcov) {
            auto v = ident::Output({gcov, "--version"});
            if (!v) return false;
            const std::string first = v->substr(0, v->find('\n'));
            return first.ends_with(" " + spec.version) || first.find(" " + spec.version + " ") != std::string::npos;
        };
        const auto names = named("gcc", "gcov");
        out.gcov = findIn(dirs, names, sameVersion);
        if (out.gcov.empty()) {
            std::vector<std::string> store;
            for (const auto& p : storePaths) store.push_back(slash(p, "bin"));
            out.gcov = findIn(store, names, sameVersion);
        }
        if (out.gcov.empty()) out.missing = std::format("gcov, of version {}, isn't in the directory of its driver {}", spec.version, cc);
    } else if (spec.kind == "clang") {
        out.llvm_profdata = findIn(dirs, named("clang", "llvm-profdata"), {});
        out.llvm_cov = findIn(dirs, named("clang", "llvm-cov"), {});
        if (out.llvm_profdata.empty() || out.llvm_cov.empty()) {
            out.missing = std::format("{} isn't in the directory of its driver {}",
                                      out.llvm_profdata.empty() && out.llvm_cov.empty() ? "llvm-profdata, nor llvm-cov,"
                                      : out.llvm_profdata.empty()                      ? "llvm-profdata"
                                                                                       : "llvm-cov",
                                      cc);
        }
    } else {
        out.missing = std::format("{} has no coverage support in Jolt", spec.kind);
    }
    return out;
}

std::string RustCoverageTools(const ident::RustToolchain& t, const oci::RootFs* fs, const std::string& name, std::string& profdata,
                              std::string& llvm_cov) {
    const std::string bin = slash(slash(slash(slash(t.sysroot, "lib"), "rustlib"), t.host), "bin");
    profdata = slash(bin, "llvm-profdata");
    llvm_cov = slash(bin, "llvm-cov");
    auto have = [&](const std::string& p) { return isRegular(fs ? inside(*fs, p) : p); };
    const bool p = have(profdata), c = have(llvm_cov);
    if (p && c) return {};
    profdata.clear();
    llvm_cov.clear();
    return std::format("the rust toolchain \"{}\" ({}, version {}) has no {} in {}: coverage measures Rust tests with llvm-profdata and llvm-cov "
                       "of its llvm-tools component (rustup component add llvm-tools)",
                       name, t.rustc, t.version, !p && !c ? "llvm-profdata and llvm-cov" : !p ? "llvm-profdata" : "llvm-cov", bin);
}

bool ExecutesCommands(const std::string& kind) {
    return !(kind == "http" || kind == dsl::LayoutKind || kind == "perl.fetch" || kind == "java.artifacts" || kind == "java.report" || kind == "patch" || kind == "tree" || kind == "archive" || kind == "git" || kind == "cxx.embed" || kind == "cxx.embed_header" ||
             kind == "go.modules" || kind == "rust.crates" || kind == "npm.packages" || kind == "npm.report" || cmake::native::IsImport(kind) || kind == "googletest.report" ||
             kind == "go.report" || kind == "rust.report" || kind == "pytest.report" || kind == "lint.report" || kind == "oci.pull" || kind == "oci.push" ||
             kind == "oci.build" || kind == "coverage.report" || publish::IsPrimitive(kind) || sbom::IsPrimitive(kind) || k8s::RunsNoCommand(kind) || cmake::testrun::IsReport(kind) ||
             kind == cmake::tmpl::Kind || kind == cxx::config::Kind);
}

bool UsesSyslibModules(const std::string& kind) {
    return kind == "cxx.compile" || kind == "cxx.scan" || kind == "cxx.tidy" || kind == "cxx.pch" || kind == "cxx.link" || kind == "cmake" || kind == "cmake.configure" ||
           kind == "cmake.import" || kind == "meson" || kind == "meson.configure" || kind == "meson.import" ||
           (cmake::native::IsEdge(kind) && kind != "ninja.edge") ||
           autotools::IsPrimitive(kind);
}

bool RunsPkgConfig(const std::string& kind) {
    return kind == "cmake" || kind == "cmake.configure" || kind == "meson" || kind == "meson.configure" ||
           (cmake::native::IsEdge(kind) && kind != "ninja.edge") || autotools::IsPrimitive(kind);  // AUTOTOOLS-001 rule 12
}

bool ResolvesLibraries(const dsl::DeclaredJob& job) {
    if (job.kind != "cmake" && job.kind != "cmake.install" && job.kind != "meson" && job.kind != "meson.install" && job.kind != "autotools.build") {
        return false;
    }
    auto it = job.fields.find("pkgconfig");
    return it != job.fields.end() && !it->second.items.empty();
}

// The module, found by Jolt's pkg-config in the directories of this
// process's PKG_CONFIG_PATH, then the pkgconfig/ subdirectory of each of
// the toolchain's default library directories and <prefix>/share/pkgconfig
// for each one's prefix, the directory above its lib* part (PKGCONFIG-002).
// Inside an image, in the image's PKG_CONFIG_PATH, its toolchain's
// directories and pkg-config's default ones, read inside the image, with
// paths inside it (SANDBOX-008).
std::variant<std::shared_ptr<const Executor::SyslibModule>, std::string> Executor::syslibModule(const Toolchain& t, const std::string& module,
                                                                                                const Root* image) {
    std::string key = t.spec.cxx + "\n" + module;
    if (image) key = image->fs.digest + "\n" + key;
    {
        std::lock_guard lock(mu_);
        if (auto it = syslibModules_.find(key); it != syslibModules_.end()) return it->second;
    }
    std::string path;
    if (image) {
        for (const auto& [k, v] : image->fs.env) {
            if (k == "PKG_CONFIG_PATH") path = v;
        }
    } else {
        path = pkgConfigPath().value_or("");
    }
    std::vector<pkgconfig::SearchDir> dirs;
    for (const auto& d : pkgconfig::SyslibSearchDirs(path, t.spec.library_dirs, image != nullptr, t.spec.target)) dirs.push_back(pkgconfig::SearchDir{d, false});
    pkgconfig::Resolver r(dirs, image ? image->fs.rootfs : std::string());
    std::variant<std::shared_ptr<const SyslibModule>, std::string> result;
    auto resolved = pkgconfig::Resolve(r, module);
    if (auto* e = std::get_if<std::string>(&resolved)) {
        result = *e;
    } else {
        auto m = std::make_shared<SyslibModule>();
        m->resolved = std::get<pkgconfig::Resolved>(std::move(resolved));
        auto dirsOf = [](const std::vector<std::string>& flags, const char* opt) {
            std::vector<std::string> out;
            for (const auto& f : flags) {
                if (!f.starts_with(opt) || f.size() <= 2) continue;
                std::string d = normal(f.substr(2));
                if (filepath::IsAbs(d) && std::find(out.begin(), out.end(), d) == out.end()) out.push_back(d);
            }
            return std::vector<std::string>(out.begin(), out.end());
        };
        m->include_dirs = dirsOf(m->resolved.cflags, "-I");
        m->lib_dirs = dirsOf(m->resolved.libs, "-L");
        result = std::shared_ptr<const SyslibModule>(std::move(m));
    }
    std::lock_guard lock(mu_);
    return syslibModules_.emplace(key, std::move(result)).first->second;
}

ident::Digest Executor::includeDir(const std::string& dir) {
    {
        std::lock_guard lock(mu_);
        if (auto it = includeDirs_.find(dir); it != includeDirs_.end()) return it->second;
    }
    // Every file below it, by its path in it and its content; a directory
    // that doesn't exist has none.
    std::vector<std::pair<std::string, ident::Digest>> files;
    // Its directories it may read; symbolic links to directories aren't
    // walked, those to files count.
    filepath::WalkDir(dir, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return d && d->IsDir() && gopp::errors::Is(err, gopp::fs::ErrPermission) ? filepath::SkipDir : filepath::SkipAll;
        const std::string p(at);
        if (p == dir || !isRegular(p)) return nullptr;
        auto h = index_.Hash(p);
        if (!h) return nullptr;
        files.emplace_back(canonicalRelative(p, dir), *h);
        return nullptr;
    });
    std::sort(files.begin(), files.end());
    ident::Hasher h;
    ident::Encoder e(h);
    e.Field("include-dir");
    e.List(files.size());
    for (const auto& [path, hash] : files) {
        e.String(path);
        e.Bytes(hash);
    }
    ident::Digest d = h.Final();
    std::lock_guard lock(mu_);
    return includeDirs_.emplace(dir, d).first->second;
}

std::vector<std::string> DependencyFile(const std::string& file) {
    auto [data, err] = os::ReadFile(file);
    std::string text = err ? std::string() : std::string(gopp::asStringView(data));
    // "target: prereq prereq", continued over lines with a backslash at the
    // end, with a backslash before a space in a path; several rules possible.
    std::vector<std::string> out;
    std::string cur;
    bool afterColon = false;
    for (std::size_t k = 0; k < text.size(); ++k) {
        char c = text[k];
        if (c == '\\' && k + 1 < text.size() && (text[k + 1] == '\n' || text[k + 1] == '\r')) {
            ++k;
            if (text[k] == '\r' && k + 1 < text.size() && text[k + 1] == '\n') ++k;
            c = ' ';
        } else if (c == '\\' && k + 1 < text.size() && text[k + 1] == ' ') {
            cur += ' ';
            ++k;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!cur.empty()) {
                if (!afterColon && cur.back() == ':') {
                    afterColon = true;
                } else if (afterColon) {
                    out.push_back(cur);
                }
                cur.clear();
            }
            if (c == '\n') afterColon = false;
            continue;
        }
        cur += c;
    }
    if (afterColon && !cur.empty()) out.push_back(cur);
    return out;
}

std::variant<std::vector<std::string>, std::string> ParseDependencyFile(std::string_view text) {
    // Logical lines, each "target...: prereq...", joined over a backslash
    // at the end of a line; a backslash before a space escapes it.
    std::vector<std::string> out;
    std::vector<std::string> tokens;
    std::string cur;
    std::size_t line = 1, start = 1;
    auto endToken = [&] {
        if (!cur.empty()) tokens.push_back(cur);
        cur.clear();
    };
    auto endLine = [&]() -> std::optional<std::string> {
        endToken();
        if (tokens.empty()) return std::nullopt;
        // The first token that ends with a colon ends the targets.
        std::size_t colon = tokens.size();
        for (std::size_t k = 0; k < tokens.size(); ++k) {
            if (tokens[k].ends_with(':')) {
                colon = k;
                break;
            }
        }
        if (colon == tokens.size()) return std::format("line {}: \"{}\" has no \"target:\"", start, tokens.front());
        if (colon == 0 && tokens[0] == ":") return std::format("line {}: the rule has no target before \":\"", start);
        for (std::size_t k = colon + 1; k < tokens.size(); ++k) {
            if (tokens[k].ends_with(':')) return std::format("line {}: \"{}\" after the rule's \":\"", start, tokens[k]);
            out.push_back(tokens[k]);
        }
        tokens.clear();
        return std::nullopt;
    };
    for (std::size_t k = 0; k < text.size(); ++k) {
        char c = text[k];
        if (c == '\\' && k + 1 < text.size() && (text[k + 1] == '\n' || text[k + 1] == '\r')) {
            ++k;
            if (text[k] == '\r' && k + 1 < text.size() && text[k + 1] == '\n') ++k;
            ++line;
            endToken();
            continue;
        }
        if (c == '\\' && k + 1 < text.size() && text[k + 1] == ' ') {
            cur += ' ';
            ++k;
            continue;
        }
        if (c == '\n') {
            if (auto e = endLine()) return *e;
            ++line;
            start = line;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            endToken();
            continue;
        }
        cur += c;
    }
    if (auto e = endLine()) return *e;
    return out;
}

namespace {
std::atomic<bool> auditByDefault{false};
}  // namespace

bool AuditByDefault() { return auditByDefault.load(std::memory_order_relaxed); }
void SetAuditByDefault(bool audit) { auditByDefault.store(audit, std::memory_order_relaxed); }

RunResult Executor::runHttp(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = download::Check(job.fields, req.task);
    if (auto* e = std::get_if<download::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const download::Job& dj = std::get<download::Job>(checked);

    // ---- the fingerprint: the request and how its bytes are kept, but
    // neither the task, its parameters nor the target, so that one download
    // serves every configuration (DOWNLOAD-001, IDENT-INV-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    for (const auto& field : download::Influences(dj)) {
        ident::Arg arg;
        for (const auto& part : field) arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.caps = job.caps;  // SANDBOX-004
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the request, outside any sandbox and without CPUs (ENGINE-005).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}\nrequest: {} {}", req.name, dj.method, dj.url));
    std::string file = slash(slash(stage, "tmp"), dj.filename);
    {
        // Its transfer line, whose total is the response's size (ENGINE-006
        // rule 26), goes before its own line.
        TransferScope transfer(transfers_, req.name, false);
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.sized = true;
        o.ctx = stop.Ctx();
        o.credentials = credentials();  // DOWNLOAD-003 rule 2
        if (auto e = download::Fetch(dj, file, o)) {
            transfer.End();
            return failed(o.credentials->Redact(*e));
        }
    }
    std::vector<std::string> files;
    if (dj.extract) {
        if (auto e = download::Unpack(dj, file, slash(slash(stage, "out"), "tree"))) return failed(std::format("{}: {}", dj.url, *e));
        // Its files, symbolic links, kept as links (CACHE-004), and empty
        // directories (CACHE-005).
        treeEntries(slash(slash(stage, "out"), "tree"), slash(stage, "out"), true, files);
        std::sort(files.begin(), files.end());
    } else {
        os::MkdirAll(slash(slash(stage, "out"), "file"), 0777);
        if (auto err = os::Rename(file, slash(slash(slash(stage, "out"), "file"), dj.filename))) {
            return failed(std::format("can't keep {}: {}", dj.filename, errText(err)));
        }
        files.push_back("file/" + dj.filename);
    }
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runPerlFetch(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    std::string modules;
    for (const auto& [n, lines] : job.files) {
        if (n != perl::ModulesFile) continue;
        for (const auto& l : lines) modules += l.Plain() + "\n";
    }
    auto field = [&](const char* name) {
        auto it = job.fields.find(name);
        return it == job.fields.end() ? std::string() : it->second.Plain();
    };
    const std::string mirror = field(perl::MirrorField);
    const std::string lock = field(perl::ModulesPathField);

    // ---- the fingerprint: the modules file's content and the mirror
    // (PERL-001 rule 9), neither the task nor the target.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    for (const auto& part : {mirror, modules}) {
        ident::Arg arg;
        arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the archives, fetched by Jolt outside any sandbox and without
    // CPUs (PERL-001 rule 5, ENGINE-005).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    // A mirror that isn't https fails the job before anything is fetched.
    if (auto e = perl::CheckMirror(mirror)) return failed(*e);
    auto parsed = perl::ParseModules(modules);
    if (auto* e = std::get_if<perl::ModulesError>(&parsed)) return failed(std::format("{}:{}: the entry \"{}\": {}", lock, e->line, e->entry, e->message));
    debug(std::format("run {}\nmirror: {}", req.name, mirror));
    const std::string archives = slash(slash(stage, "out"), "archives");
    {
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        if (auto e = perl::FetchArchives(std::get<std::vector<perl::Module>>(parsed), mirror, archives, slash(stage, "tmp"), o)) {
            transfer.End();
            return failed(*e);
        }
    }
    os::MkdirAll(archives, 0777);
    std::vector<std::string> files;
    for (const auto& m : std::get<std::vector<perl::Module>>(parsed)) files.push_back("archives/" + m.archive);
    if (files.empty()) {
        // An empty modules file: the empty directory is the artifact (CACHE-005).
        treeEntries(slash(stage, "out"), slash(stage, "out"), true, files);
    }
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runDotnetPackages(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto field = [&](const char* name) {
        auto it = job.fields.find(name);
        return it == job.fields.end() ? std::string() : it->second.Plain();
    };
    const std::string lockText = field(dotnet::LockTextField);
    const std::string lockPath = field(dotnet::LockPathField);
    const std::string source = field(dotnet::SourceField);

    // ---- the fingerprint: the lock file's content only, neither the
    // source nor the packages, which the lock's hashes pin (DOTNET-001
    // rule 11).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    {
        ident::Arg arg;
        arg.push_back({ident::ArgPart::Kind::text, lockText, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the packages, fetched by Jolt outside any sandbox and without
    // CPUs (DOTNET-001 rule 8, ENGINE-005).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    if (!source.starts_with("https://")) return failed(std::format("the NuGet source \"{}\" isn't an https URL", source));
    auto parsed = dotnet::ParseLock(lockText);
    if (auto* e = std::get_if<dotnet::LockError>(&parsed)) {
        return failed(std::format("{}{}: {}", lockPath, e->line ? std::format(":{}", e->line) : std::format(": the field {}", e->field), e->message));
    }
    debug(std::format("run {}\nsource: {}", req.name, source));
    const std::string dir = slash(slash(stage, "out"), "packages");
    os::MkdirAll(dir, 0777);
    {
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        o.credentials = credentials();  // DOWNLOAD-003 rule 2
        if (auto e = dotnet::FetchPackages(std::get<dotnet::Lock>(parsed), source, dir, slash(stage, "tmp"), o)) {
            transfer.End();
            return failed(o.credentials->Redact(*e));
        }
    }
    std::vector<std::string> files;
    treeEntries(slash(stage, "out"), slash(stage, "out"), true, files);
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runJavaArtifacts(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    std::string text;
    for (const auto& [n, lines] : job.files) {
        if (n != java::LockFile) continue;
        for (const auto& l : lines) text += l.Plain() + "\n";
    }
    // The lock's lines, joined: without the newline its last line ended
    // without.
    if (!text.empty()) text.pop_back();
    auto field = [&](const char* name) {
        auto it = job.fields.find(name);
        return it == job.fields.end() ? std::string() : it->second.Plain();
    };
    const std::string repository = field(java::RepositoryField);
    const std::string lockPath = field(java::LockPathField);

    // ---- the fingerprint: the lock file's content only, neither the
    // repository, the task nor the target (JAVA-001 rule 10).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    {
        ident::Arg arg;
        arg.push_back({ident::ArgPart::Kind::text, text, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the jars, fetched by Jolt outside any sandbox and without CPUs
    // (JAVA-001 rule 7, ENGINE-005).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    // A repository that isn't https fails the job before anything is
    // fetched (SEC-INV-001).
    if (!java::HttpsUrl(repository)) return failed(std::format("the Maven repository \"{}\" isn't an https URL", repository));
    auto parsed = java::ParseLock(text);
    if (auto* e = std::get_if<java::LockError>(&parsed)) return failed(std::format("the lock file {}: {}", lockPath, e->String()));
    const java::Lock& lock = std::get<java::Lock>(parsed);
    debug(std::format("run {}\nrepository: {}", req.name, repository));
    const std::string dir = slash(slash(stage, "out"), java::ArtifactsDir);
    {
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        o.credentials = credentials();  // DOWNLOAD-003 rule 2
        if (auto e = java::FetchJars(lock, repository, dir, slash(stage, "tmp"), o)) {
            transfer.End();
            return failed(o.credentials->Redact(*e));
        }
    }
    os::MkdirAll(dir, 0777);
    std::vector<std::string> files;
    for (const auto& [key, e] : lock.entries) files.push_back(std::string(java::ArtifactsDir) + "/" + e.coordinate.JarPath());
    if (files.empty()) treeEntries(slash(stage, "out"), slash(stage, "out"), true, files);
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runGit(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = git::Check(job.fields, req.task);
    if (auto* e = std::get_if<git::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const git::Job& gj = std::get<git::Job>(checked);

    // ---- the fingerprint: what is checked out, but neither how it is
    // fetched (depth, reference), git's identity, the task, its parameters
    // nor the target, so that one checkout serves every configuration
    // (DOWNLOAD-002, IDENT-INV-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    for (const auto& field : git::Influences(gj)) {
        ident::Arg arg;
        for (const auto& part : field) arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.caps = job.caps;  // SANDBOX-004
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the checkout, with the machine's git, outside any sandbox and
    // without CPUs (DSL-015, ENGINE-005).
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    git::Programs progs;
    auto exe = findProgram("git");
    if (!exe) return failed(std::format("the host program \"git\" isn't on the PATH of {}", machineName()));
    progs.git = absoluteNormal(*exe);
    if (gj.lfs) {
        auto lfs = findProgram("git-lfs");
        if (!lfs) {
            return failed(std::format("{} at {}: the host program \"git-lfs\", which fetches its LFS objects, isn't on the PATH of {}", gj.url, gj.rev,
                                      machineName()));
        }
        progs.lfs = absoluteNormal(*lfs);
    }
    if (nix_ && nixVariables_) {
        progs.path = nix_->Variable("PATH").value_or("");
    } else if (auto [p, set] = os::LookupEnv("PATH"); set) {
        progs.path = p.str();
    }
    // The machine's OpenSSH client, for ssh URLs (DOWNLOAD-003 rule 3).
    if (auto ssh = findProgram("ssh")) progs.ssh = absoluteNormal(*ssh);
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    debug(std::format("run {}\ngit: {} at {}", req.name, gj.url, gj.rev));
    {
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        git::Options o = git_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        o.credentials = credentials();  // DOWNLOAD-003 rules 2 and 3
        if (auto e = git::Checkout(gj, progs, slash(stage, "tmp"), slash(slash(stage, "out"), "tree"), o)) {
            transfer.End();
            return failed(o.credentials->Redact(*e));
        }
    }
    // Its files, symbolic links, kept as links (CACHE-004), and empty
    // directories (CACHE-005).
    std::vector<std::string> files;
    if (auto err = treeEntries(slash(slash(stage, "out"), "tree"), slash(stage, "out"), true, files)) {
        return failed(std::format("can't read the checkout: {}", errText(err)));
    }
    std::sort(files.begin(), files.end());
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

namespace {

std::optional<std::string> readWhole(const std::string& p) {
    auto [data, err] = os::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

// The entries of a CMakeCache.txt: NAME:TYPE=VALUE.
std::map<std::string, std::string> cmakeCache(const std::string& text) {
    std::map<std::string, std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#' || line.starts_with("//")) continue;
        auto colon = line.find(':');
        auto eq = line.find('=');
        if (colon == std::string::npos || eq == std::string::npos || colon > eq) continue;
        out[line.substr(0, colon)] = line.substr(eq + 1);
    }
    return out;
}

// Whether the artifact fp holds the path text: the file, or something
// below the directory (DSL-002, DSL-008).
bool artifactHas(cache::LocalCache& cache, const std::string& fp, const std::string& text) {
    auto a = cache.Read(fp);
    auto* art = std::get_if<cache::Artifact>(&a);
    if (!art) return true;  // the error is Extract's to report
    // "" is the whole output, as the dir of a file at its top (DSL-002).
    std::string dir = text.empty() || text.ends_with("/") ? text : text + "/";
    // An empty directory is an entry of its own, named without its "/" (CACHE-005).
    return std::any_of(art->files.begin(), art->files.end(),
                       [&](const cache::FileEntry& f) { return f.path == text || f.path + "/" == dir || f.path.starts_with(dir); });
}

// The error of a job whose input names a path that the output of the job
// producing it doesn't have, as src.dir / "cc" for a tree without cc
// (DSL-002): it names the job, the path and, for a path into a
// dependency's artifact, the dependency and its artifact, which staged
// names as <config>/<task>/<artifact>/<path> (CXX-001).
std::string missingPath(const RunRequest& req, const std::string& producer, const std::string& text) {
    auto decode = [](const std::string& s) {
        std::string out;
        for (std::size_t k = 0; k < s.size(); ++k) {
            if (s[k] == '%' && k + 2 < s.size()) {
                out += static_cast<char>(std::stoi(s.substr(k + 1, 2), nullptr, 16));
                k += 2;
            } else {
                out += s[k];
            }
        }
        return out;
    };
    for (const auto& [key, where] : req.staged.Each()) {
        if (!key.starts_with(producer + "\n")) continue;
        std::string at = key.substr(producer.size() + 1);
        if (at != text && !(at.ends_with("/") && text.starts_with(at)) && !text.starts_with(at + "/")) continue;
        std::vector<std::string> parts;
        for (std::size_t k = 0, slash = 0; k <= where.size() && parts.size() < 3; k = slash + 1) {
            slash = where.find('/', k);
            if (slash == std::string::npos) slash = where.size();
            parts.push_back(where.substr(k, slash - k));
        }
        if (parts.size() < 3) break;
        return std::format("{}: the artifact \"{}\" of the dependency \"{}\" has no \"{}\"", req.name, decode(parts[2]), decode(parts[1]), text);
    }
    return std::format("{}: the output of the job \"{}\" has no \"{}\"", req.name, producer, text);
}

// Whether the tool's files are staged by name, with its task's lib
// artifact (DSL-037 rules 10 to 12): every file has a place below
// deps/<config>/<task>/ (req.staged), its programs in one artifact
// directory, and some file is in the lib/ beside that directory. Returns
// <config>/<task>. Otherwise the tool's bin artifact is assembled in
// tools/<name>/ (DSL-008).
std::optional<std::string> stagedByName(const RunRequest& req, const ToolFiles& tf) {
    const dsl::Value* prog = tf.program ? &*tf.program : tf.programs.empty() ? nullptr : &tf.programs.begin()->second;
    if (!prog || tf.files.empty()) return std::nullopt;
    auto whereOf = [&](const dsl::Value& v) -> const std::string* {
        return req.staged.Find(StagedKey(v.producer, v.text));
    };
    const std::string* w = whereOf(*prog);
    if (!w || !w->ends_with("/" + prog->text)) return std::nullopt;
    const std::string art = w->substr(0, w->size() - prog->text.size() - 1);
    const auto slashAt = art.rfind('/');
    if (slashAt == std::string::npos) return std::nullopt;
    const std::string task = art.substr(0, slashAt);
    bool lib = false;
    for (const auto& f : tf.files) {
        const std::string* fw = whereOf(f);
        if (!fw || !fw->starts_with(task + "/")) return std::nullopt;
        if (fw->starts_with(task + "/lib/")) lib = true;
    }
    if (!lib) return std::nullopt;
    return task;
}

// The key of a file of a CMake project's source directory in include
// records: its workspace path, or its producer and its path in that job's
// artifact (CMAKE-002, IDENT-002).
std::string sourceKey(const dsl::Value& srcdir, const std::string& rel) {
    if (!srcdir.producer.empty()) return srcdir.producer + ":" + srcdir.text + rel;
    return normal(slash(srcdir.text, rel));
}

// The value that names a file or directory of a dependency's artifact, by
// the path where a rule.ninja job sees it staged below /jolt/deps: the
// innermost staged file or directory that holds it (NINJA-001 rule 6).
std::optional<dsl::Value> stagedValue(const RunRequest& req, const std::string& path) {
    const std::string deps = std::string(cmake::native::DepsDir) + "/";
    const std::string p = normal(path);
    if (!p.starts_with(deps)) return std::nullopt;
    const std::string rel = p.substr(deps.size());
    const std::pair<const std::string, std::string>* best = nullptr;
    std::size_t bestSize = 0;
    for (const auto& entry : req.staged.Each()) {
        std::string where = entry.second;
        while (where.ends_with("/")) where.pop_back();
        if (where.empty() || (rel != where && !rel.starts_with(where + "/"))) continue;
        if (!best || where.size() > bestSize) {
            best = &entry;
            bestSize = where.size();
        }
    }
    if (!best) return std::nullopt;
    const auto nl = best->first.find('\n');
    if (nl == std::string::npos) return std::nullopt;
    const std::string producer = best->first.substr(0, nl);
    std::string text = best->first.substr(nl + 1);
    if (rel.size() > bestSize) {
        // "" is the whole artifact, as a laid-out artifact's root (DSL-037).
        if (!text.empty() && !text.ends_with("/")) text += "/";
        text += rel.substr(bestSize + 1);
    }
    return producer.empty() ? dsl::Value::Path(text) : dsl::Value::Generated(producer, text);
}

// Where a rule.ninja job sees a file of a dependency's artifact staged,
// relative to /jolt/deps: the inverse of stagedValue.
std::optional<std::string> stagedWhere(const RunRequest& req, const dsl::Value& v) {
    if (const std::string* it = req.staged.Find(StagedKey(v.producer, v.text))) return *it;
    std::optional<std::string> found;
    std::size_t foundSize = 0;
    for (const auto& [key, where] : req.staged.Each()) {
        const auto nl = key.find('\n');
        if (nl == std::string::npos || key.compare(0, nl, v.producer) != 0 || nl != v.producer.size()) continue;
        std::string text = key.substr(nl + 1);
        while (text.ends_with("/")) text.pop_back();
        // "" is the whole of a job's artifact, as a laid-out artifact's
        // root (DSL-037), which holds every path of it.
        if (text.empty() ? v.producer.empty() || v.text.empty() : !v.text.starts_with(text + "/")) continue;
        if (found && text.size() < foundSize) continue;
        std::string at = where;
        while (at.ends_with("/")) at.pop_back();
        found = text.empty() ? at + "/" + v.text : at + v.text.substr(text.size());
        foundSize = text.size();
    }
    return found;
}

}  // namespace

RunResult Executor::runImport(const RunRequest& req) {
    namespace native = cmake::native;
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto cfg = job.fields.find("configured");
    if (cfg == job.fields.end() || cfg->second.items.empty()) {
        res.error = std::format("{}: the import job has no configure job", req.name);
        return res;
    }
    const dsl::Value& configured = cfg->second.items.front();
    const ident::Digest configureFp = req.producers.at(configured.producer);

    const bool meson = job.kind == "meson.import";  // MESON-002
    // The host programs its jobs may run, by their paths on this machine,
    // which commands may name (DSL-015); cmake's (or meson's) and ninja's
    // are those the configure job ran.
    std::vector<std::pair<std::string, std::string>> hostPaths;
    for (const auto& name : job.hosts) {
        if (name == (meson ? "meson" : "cmake") || name == "ninja") continue;
        auto h = host(req.workspace, name, *req.config);
        if (auto* e = std::get_if<std::string>(&h)) {
            res.error = std::format("{}: {}", req.name, *e);
            return res;
        }
        hostPaths.emplace_back(std::get<Host>(h).exe, "host." + name);
    }
    // Where the configure job saw its dependencies' install trees, at
    // fixed paths: paths below them are files of their artifacts
    // (CMAKE-002, MESON-002).
    std::vector<std::string> depRoots;
    if (auto pp = job.fields.find("prefix_path"); pp != job.fields.end()) {
        for (const auto& v : pp->second.items) {
            const std::string* st = req.staged.Find(StagedKey(v.producer, v.text));
            if (!st) continue;
            std::string root = normal(slash(native::DepsDir, *st));
            while (root.size() > 1 && root.ends_with("/")) root.pop_back();
            depRoots.push_back(root);
        }
    }

    // ---- the fingerprint: the configure job's, the targets and the host
    // programs, from which its result is known (CMAKE-002).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.generated.push_back(ident::GeneratedInput{configureFp, configured.text});
    ident::Arg targets{{ident::ArgPart::Kind::text, "targets", {}}};
    if (auto t = job.fields.find("targets"); t != job.fields.end()) {
        for (const auto& v : t->second.items) targets.push_back({ident::ArgPart::Kind::text, v.Plain(), {}});
    }
    inf.run.push_back(std::move(targets));
    for (const auto& name : job.hosts) inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, "host", {}}, {ident::ArgPart::Kind::text, name, {}}});
    for (const auto& [path, placeholder] : hostPaths) {
        inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, placeholder, {}}, {ident::ArgPart::Kind::text, path, {}}});
    }
    for (const auto& root : depRoots) inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, "dependency", {}}, {ident::ArgPart::Kind::text, root, {}}});
    inf.outputs = job.outputs;
    inf.caps = job.caps;  // SANDBOX-004
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the import, outside any sandbox and without CPUs (ENGINE-005).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    const std::string configureHex = ident::Hex(configureFp);
    auto manifest = cache_.Read(configureHex);
    if (auto* e = std::get_if<std::string>(&manifest)) return failed(*e);
    std::set<std::string> files;
    for (const auto& f : std::get<cache::Artifact>(manifest).files) files.insert(f.path);
    if (auto e = cache_.Extract(configureHex, slash(stage, "tmp"))) return failed(*e);
    std::string build = slash(slash(stage, "tmp"), configured.text);
    auto graph = cmake::ninja::Parse("build.ninja", [&](const std::string& rel) -> std::optional<std::string> {
        std::string p = filepath::IsAbs(rel) ? rel : slash(build, rel);
        // Files below the build directory, as the configure job wrote them.
        if (filepath::IsAbs(rel)) {
            std::string r = normal(rel);
            if (!r.starts_with(std::string(native::BuildDir) + "/")) return std::nullopt;
            p = slash(build, r.substr(std::string(native::BuildDir).size() + 1));
        }
        return readWhole(p);
    });
    if (auto* e = std::get_if<std::string>(&graph)) return failed(*e);
    const auto& g = std::get<cmake::ninja::Graph>(graph);

    cmake::ninja::ImportOptions o;
    o.source_dir = native::SourceDir;
    o.build_dir = native::BuildDir;
    if (auto t = job.fields.find("targets"); t != job.fields.end()) {
        for (const auto& v : t->second.items) o.targets.push_back(v.Plain());
    }
    if (meson) {
        // The toolchain, as the configure job's native file names it, and
        // meson and its interpreter, as its regenerate edge runs them,
        // become their placeholders (MESON-002).
        o.programs = meson::ConfiguredPrograms(readWhole(slash(build, meson::NativeFile)).value_or(""), g);
        // Meson's default targets.
        if (!g.defaults.empty()) o.default_targets = g.defaults;
        o.command_outputs = true;
        // The links the configure job left out of its artifact, which the
        // edges that output what they name make (MESON-002 rule 17).
        o.links = meson::ParseLinks(readWhole(slash(build, meson::LinksFile)).value_or(""));
    } else {
        // The toolchain, cmake and ninja, as the configure job ran them,
        // become their placeholders.
        auto entries = cmakeCache(readWhole(slash(build, "CMakeCache.txt")).value_or(""));
        for (auto [entry, placeholder] : {std::pair{"CMAKE_C_COMPILER", "toolchain.cc"}, std::pair{"CMAKE_CXX_COMPILER", "toolchain.cxx"},
                                          std::pair{"CMAKE_AR", "toolchain.ar"}, std::pair{"CMAKE_SYSROOT", "toolchain.sysroot"},
                                          std::pair{"CMAKE_COMMAND", "host.cmake"}, std::pair{"CMAKE_MAKE_PROGRAM", "host.ninja"}}) {
            auto it = entries.find(entry);
            if (it != entries.end() && it->second.starts_with("/")) o.programs.emplace_back(it->second, placeholder);
        }
    }
    // And so do the host programs.
    for (const auto& hp : hostPaths) o.programs.push_back(hp);
    // /bin/sh, and Jolt's pkg-config, which a command may run by the path
    // configure found it at, the same on every machine (PKGCONFIG-001).
    o.allowed = {"/bin/sh", slash(slash(pkgconfig::JobDir, "bin"), "pkg-config")};
    o.dependencies = depRoots;
    o.configured = [&](const std::string& rel) { return !rel.empty() && files.contains(configured.text + rel); };
    auto edges = cmake::ninja::Import(g, o);
    if (auto* e = std::get_if<std::string>(&edges)) return failed(*e);
    const std::string edgesFile = native::EdgesFileOf(job.kind);
    writeText(slash(slash(stage, "out"), edgesFile), native::EncodeEdges(job.kind, std::get<std::vector<cmake::ninja::Imported>>(edges)));
    if (auto e = cache_.Store(fp, slash(stage, "out"), {edgesFile}, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runNinjaImport(const RunRequest& req, const std::string& root) {
    namespace native = cmake::native;
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto fileIt = job.fields.find("file");
    if (fileIt == job.fields.end()) {
        res.error = std::format("{}: the import job has no file", req.name);
        return res;
    }
    const dsl::Value& file = fileIt->second;
    const dsl::Value dir = ninja::BuildDirOf(file);
    const bool opaque = job.fields.contains("opaque") && job.fields.at("opaque").b;
    std::string dirText = dir.text == "." ? std::string() : dir.text;
    while (dirText.ends_with("/")) dirText.pop_back();
    const std::string name = fileName(file.text);
    std::vector<std::string> targets;
    if (auto t = job.fields.find("targets"); t != job.fields.end()) {
        for (const auto& v : t->second.items) targets.push_back(v.Plain());
    }

    // The toolchain and the host programs the task grants, which commands
    // may name by their paths (NINJA-001 rules 4 and 6).
    auto tc = toolchain(*req.config, req.own_toolchain);
    if (auto* e = std::get_if<std::string>(&tc)) {
        res.error = std::format("{}: {}", req.name, *e);
        return res;
    }
    const Toolchain& t = std::get<Toolchain>(tc);
    std::vector<std::pair<std::string, std::string>> hostPaths;
    for (const auto& h : job.hosts) {
        auto found = host(req.workspace, h, *req.config);
        if (auto* e = std::get_if<std::string>(&found)) {
            res.error = std::format("{}: {}", req.name, *e);
            return res;
        }
        hostPaths.emplace_back(std::get<Host>(found).exe, "host." + h);
    }

    // Where its dependencies' artifacts are staged, as the jobs that
    // generate a build file see them: a path below one is a file of that
    // artifact (NINJA-001 rule 6).
    std::vector<std::string> depRoots;
    for (const auto& [key, where] : req.staged.Each()) {
        std::string at = normal(slash(native::DepsDir, where));
        while (at.size() > 1 && at.ends_with("/")) at.pop_back();
        depRoots.push_back(std::move(at));
    }
    std::sort(depRoots.begin(), depRoots.end());
    depRoots.erase(std::unique(depRoots.begin(), depRoots.end()), depRoots.end());

    // ---- the fingerprint: the file and those it includes, or the job that
    // generates it, the targets, the toolchain, the host programs and where
    // its dependencies' artifacts are staged (NINJA-001 rule 5).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    std::optional<std::variant<cmake::ninja::Graph, std::string>> parsed;
    const std::string wsRoot = normal(root);
    if (file.producer.empty()) {
        // Parsed now: the files it reads count by content.
        std::vector<std::string> read;
        parsed = cmake::ninja::Parse(name, [&](const std::string& rel) -> std::optional<std::string> {
            if (filepath::IsAbs(rel)) return std::nullopt;
            const std::string p = normal(dirText.empty() ? rel : slash(dirText, rel));
            read.push_back(p);
            return readWhole(slash(wsRoot, p));
        });
        for (const auto& p : read) {
            auto id = ident::IdentifyFile(wsRoot, p, &index_);
            if (auto* f = std::get_if<ident::FileId>(&id)) inf.inputs.push_back(*f);
        }
    } else {
        auto pit = req.producers.find(file.producer);
        if (pit == req.producers.end()) {
            res.error = std::format("{}: the job that generates {} isn't known", req.name, file.text);
            return res;
        }
        inf.generated.push_back(ident::GeneratedInput{pit->second, file.text});
    }
    auto text = [](const std::string& s) { return ident::ArgPart{ident::ArgPart::Kind::text, s, {}}; };
    ident::Arg targetsArg{text("targets")};
    for (const auto& x : targets) targetsArg.push_back(text(x));
    inf.run.push_back(std::move(targetsArg));
    inf.run.push_back(ident::Arg{text("opaque"), text(opaque ? "true" : "false")});
    inf.run.push_back(ident::Arg{text("build directory"), text(dir.text)});
    // What its result holds (ninja::Encode), as it is read.
    inf.run.push_back(ident::Arg{text("result"), text("4")});
    // On a Windows execution platform, its paths and options are read as
    // Windows has them (rule 6).
    const bool windows = req.config && req.config->exec_os == "windows";
    if (windows) inf.run.push_back(ident::Arg{text("execution platform"), text("windows")});
    for (const auto& [p, placeholder] :
         {std::pair{t.spec.cc, std::string("toolchain.cc")}, std::pair{t.spec.cxx, std::string("toolchain.cxx")}, std::pair{t.spec.ar, std::string("toolchain.ar")}}) {
        inf.run.push_back(ident::Arg{text(placeholder), text(p)});
    }
    for (const auto& b : t.bin_dirs) inf.run.push_back(ident::Arg{text("toolchain bin"), text(b)});
    for (const auto& [p, placeholder] : hostPaths) inf.run.push_back(ident::Arg{text(placeholder), text(p)});
    if (!depRoots.empty()) {
        ident::Arg deps{text("dependencies")};
        for (const auto& d : depRoots) deps.push_back(text(d));
        inf.run.push_back(std::move(deps));
    }
    // The opaque job's inputs, which the import passes on (rule 13).
    if (opaque && file.producer.empty()) {
        ident::Arg inputs{text("inputs")};
        for (const auto& in : job.inputs) inputs.push_back(text(in.text));
        inf.run.push_back(std::move(inputs));
    }
    inf.outputs = job.outputs;
    inf.caps = job.caps;  // SANDBOX-004
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the import, outside any sandbox and without CPUs (ENGINE-005).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    // Where the build directory's files are: the workspace, or the
    // generating job's artifact or the dependency's, extracted.
    std::function<bool(const std::string&)> source;
    std::set<std::string> artifactFiles;
    if (file.producer.empty()) {
        source = [&](const std::string& rel) {
            auto at = ninja::SourceAt(dir, rel);
            return at && isRegular(slash(wsRoot, at->text));
        };
    } else {
        const std::string hex = ident::Hex(req.producers.at(file.producer));
        auto manifest = cache_.Read(hex);
        if (auto* e = std::get_if<std::string>(&manifest)) return failed(*e);
        for (const auto& f : std::get<cache::Artifact>(manifest).files) artifactFiles.insert(f.path);
        if (!artifactFiles.contains(file.text)) return failed(std::format("the Ninja build file {} isn't in the output of {}", file.text, file.producer));
        if (auto e = cache_.Extract(hex, slash(stage, "tmp"))) return failed(*e);
        const std::string base = slash(slash(stage, "tmp"), dirText);
        parsed = cmake::ninja::Parse(name, [&](const std::string& rel) -> std::optional<std::string> {
            if (filepath::IsAbs(rel)) return std::nullopt;
            return readWhole(slash(base, rel));
        });
        source = [&](const std::string& rel) {
            auto at = ninja::SourceAt(dir, rel);
            return at && artifactFiles.contains(at->text);
        };
    }
    if (auto* e = std::get_if<std::string>(&*parsed)) return failed(std::format("{}: {}", file.text, *e));
    const auto& g = std::get<cmake::ninja::Graph>(*parsed);

    cmake::ninja::ImportOptions o;
    o.source_dir.clear();
    const std::string jobBuild = ninja::JobBuildDir(dir);
    o.build_dir = jobBuild;
    o.file = file.text;
    o.targets = targets;
    o.default_targets = cmake::ninja::DefaultTargets(g, jobBuild);
    o.source = source;
    // A ../ path only where the build directory's workspace or artifact
    // holds it (rule 6).
    o.readable = [&](const std::string& rel) { return ninja::SourceAt(dir, rel).has_value(); };
    o.dependencies = depRoots;
    o.workspaces = {wsRoot};
    for (const auto& [p, placeholder] :
         {std::pair{t.spec.cc, std::string("toolchain.cc")}, std::pair{t.spec.cxx, std::string("toolchain.cxx")}, std::pair{t.spec.ar, std::string("toolchain.ar")}}) {
        if (filepath::IsAbs(p)) o.programs.emplace_back(p, placeholder);
    }
    for (const auto& hp : hostPaths) o.programs.push_back(hp);
    o.allowed = {"/bin/sh"};
    o.allowed_dirs = t.bin_dirs;
    // A /word that names no file or directory here is an option on a
    // deps = msvc edge and on Windows (rule 6).
    o.windows = windows;
    o.exists = [](const std::string& p) { return !os::Stat(p).second; };
    ninja::Result result;
    result.opaque = opaque;
    if (opaque) {
        // Only its targets are checked (rule 14): the run is Ninja's.
        std::set<std::string> outputs;
        for (const auto& e : g.edges) {
            for (const auto& p : e.outputs) outputs.insert(normal(filepath::IsAbs(p) ? p : slash(jobBuild, p)));
        }
        for (const auto& x : targets) {
            if (!outputs.contains(normal(filepath::IsAbs(x) ? x : slash(jobBuild, x)))) return failed(std::format("{} has no target \"{}\"", file.text, x));
        }
    } else {
        auto edges = cmake::ninja::Import(g, o);
        if (auto* e = std::get_if<std::string>(&edges)) return failed(*e);
        result.edges = std::get<std::vector<cmake::ninja::Imported>>(std::move(edges));
        // Where a compile's candidate headers are (rule 9): the tree the
        // build file's paths reach, through ../ or by absolute paths into
        // the workspace or artifact its build directory is in.
        std::vector<std::string> roots = {ninja::JobRoot};
        if (file.producer.empty()) roots.push_back(wsRoot);
        result.tree = ninja::ReachedTree(g, dir, roots);
        // A workspace file by its workspace path, which is where every
        // machine has it; a file of a dependency's artifact by where jobs
        // see it staged, which the created jobs read from that artifact.
        for (auto& e : result.edges) {
            for (auto& in : e.inputs) {
                if (in.kind == cmake::ninja::FileRef::Kind::workspace) in.path = relativeTo(in.path, wsRoot);
                if (in.kind == cmake::ninja::FileRef::Kind::dependency) {
                    in.path = in.path.empty() ? depRoots.at(in.edge) : slash(depRoots.at(in.edge), in.path);
                    in.edge = 0;
                }
            }
        }
    }
    result.files = cmake::ninja::TargetFiles(g, o);
    writeText(slash(slash(stage, "out"), ninja::EdgesFile), ninja::Encode(result));
    if (auto e = cache_.Store(fp, slash(stage, "out"), {ninja::EdgesFile}, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> Executor::Created(const RunRequest& req, const ident::Digest& fp) {
    const bool goList = req.job && req.job->kind == "go.list";  // GO-002
    const bool rustList = req.job && req.job->kind == "rust.list";  // RUST-002
    const bool pytestList = req.job && req.job->kind == "pytest.list";  // PYTHON-002
    const bool javaList = req.job && req.job->kind == "java.list";      // JAVA-004
    const bool testList = req.job && cmake::testrun::IsList(req.job->kind);  // CMAKE-003, MESON-003
    const bool list = req.job && (req.job->kind == "googletest.list" || goList || rustList || pytestList || javaList || testList);  // CXX-008
    if (!req.job || (!cmake::native::IsImport(req.job->kind) && !list)) return std::format("{}: creates no jobs", req.name);
    if (list && req.job->outputs.empty()) return std::format("{}: the list job has no listing", req.name);
    const std::string listing = list ? req.job->outputs.front() : req.job->kind == "ninja.import" ? std::string(ninja::EdgesFile) : cmake::native::EdgesFileOf(req.job->kind);
    std::optional<std::string> text;
    if (req.inspect) {
        // Read where the cache keeps it, neither counted as a use nor
        // checked: jolt inspect changes nothing in the local cache
        // (ENGINE-009 rules 15 and 16).
        if (!cache_.Contains(ident::Hex(fp))) return std::format("{}: its artifact isn't in the local cache", req.name);
        text = readWhole(slash(cache_.FilesDir(ident::Hex(fp)), listing));
    } else {
        std::string file = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}.edges", ident::Hex(fp).substr(0, 16), randomSuffix()));
        os::MkdirAll(parentPath(file), 0777);
        if (auto e = cache_.ExtractFile(ident::Hex(fp), listing, file)) return std::format("{}: {}", req.name, *e);
        text = readWhole(file);
        os::Remove(file);
    }
    if (!text) return std::format("{}: can't read the jobs it created", req.name);
    if (testList) return createdTests(req, fp, *text);
    if (goList) return golang::CreatedJobs(*req.job, *text);
    if (rustList) return rust::CreatedJobs(*req.job, *text);
    if (pytestList) return python::CreatedPytestJobs(*req.job, *text);
    if (javaList) return java::CreatedJobs(*req.job, *text);
    if (list) return cxx::googletest::CreatedJobs(*req.job, *text);
    // A command line runs as it is on Windows (NINJA-001 rule 7); a file of
    // a dependency's artifact is read from it (rule 6).
    if (req.job->kind == "ninja.import") {
        return ninja::CreatedJobs(*req.job, *text, req.config && req.config->exec_os == "windows",
                                  [&](const std::string& p) { return stagedValue(req, p); });
    }
    return cmake::native::CreatedJobs(*req.job, *text);
}

// The cmake.test or meson.test jobs of a list job (CMAKE-003 rule 3,
// MESON-003 rule 3): what its commands may name, from the configure job's
// artifact, the imported jobs' outputs it was given, the host programs and
// srcdir.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> Executor::createdTests(const RunRequest& req, const ident::Digest& fp, const std::string& listing) {
    const dsl::DeclaredJob& job = *req.job;
    cmake::testrun::Listing l;
    l.tests = listing;
    auto fieldOf = [&](const char* name) -> const dsl::Value* {
        auto it = job.fields.find(name);
        if (it == job.fields.end()) return nullptr;
        if (it->second.kind == dsl::Value::Kind::list) return it->second.items.empty() ? nullptr : &it->second.items.front();
        return &it->second;
    };
    const dsl::Value* configured = fieldOf("configured");
    const dsl::Value* srcdir = fieldOf("srcdir");
    if (!configured || !srcdir) return std::format("{}: the list job has no configured or srcdir", req.name);
    // A file of an artifact, extracted where the cache keeps it.
    auto artifactFiles = [&](const std::string& producer) -> std::shared_ptr<std::set<std::string>> {
        auto out = std::make_shared<std::set<std::string>>();
        auto p = req.producers.find(producer);
        if (p == req.producers.end()) return out;
        if (auto a = cache_.Read(ident::Hex(p->second), false); auto* art = std::get_if<cache::Artifact>(&a)) {
            for (const auto& f : art->files) out->insert(f.path);
        }
        return out;
    };
    if (job.kind == "meson.test_list") {
        std::string file = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}.targets", ident::Hex(fp).substr(0, 16), randomSuffix()));
        if (req.inspect) {
            l.targets = readWhole(slash(cache_.FilesDir(ident::Hex(fp)), cmake::testrun::MesonTargetsFile)).value_or("");
        } else if (!cache_.ExtractFile(ident::Hex(fp), cmake::testrun::MesonTargetsFile, file)) {
            l.targets = readWhole(file).value_or("");
            os::Remove(file);
        }
    }
    auto configuredFiles = artifactFiles(configured->producer);
    const std::string cfgDir = configured->text;
    l.configured = [configuredFiles, cfgDir](const std::string& rel) { return configuredFiles->contains(cfgDir + rel); };
    for (const auto& in : job.inputs) {
        if (in.producer.empty() || in.producer == configured->producer || !in.text.starts_with("build/")) continue;
        l.outputs.emplace(in.text.substr(6), in);
    }
    if (job.kind == "cmake.test_list") {
        // The programs the CTestTestfile.cmake files of the configure job's
        // artifact name, for the tests ctest lists without a command: the
        // first argument of each add_test, as the machine's PATH finds it.
        auto programs = std::make_shared<std::map<std::string, std::string>>();
        if (auto p = req.producers.find(configured->producer); p != req.producers.end()) {
            const std::string files = cache_.FilesDir(ident::Hex(p->second));
            for (const auto& f : *configuredFiles) {
                if (f != "CTestTestfile.cmake" && !f.ends_with("/CTestTestfile.cmake")) continue;
                auto text = readWhole(slash(files, f));
                if (!text) continue;
                for (std::string_view line : std::views::split(std::string_view(*text), '\n') | std::views::transform([](auto r) { return std::string_view(r.begin(), r.end()); })) {
                    if (!line.starts_with("add_test(")) continue;
                    line.remove_prefix(9);
                    std::string name;
                    if (line.starts_with("\"")) {
                        auto end = line.find('"', 1);
                        if (end == std::string_view::npos) continue;
                        name = line.substr(1, end - 1);
                        line.remove_prefix(end + 1);
                    } else if (line.starts_with("[")) {
                        auto open = line.find('[', 1);
                        if (open == std::string_view::npos) continue;
                        const std::string close = "]" + std::string(line.substr(1, open - 1)) + "]";
                        auto end = line.find(close, open + 1);
                        if (end == std::string_view::npos) continue;
                        name = line.substr(open + 1, end - open - 1);
                        line.remove_prefix(end + close.size());
                    } else {
                        auto end = line.find(' ');
                        if (end == std::string_view::npos) continue;
                        name = line.substr(0, end);
                        line.remove_prefix(end);
                    }
                    auto q = line.find('"');
                    auto e = q == std::string_view::npos ? q : line.find('"', q + 1);
                    if (e == std::string_view::npos) continue;
                    std::string program(line.substr(q + 1, e - q - 1));
                    if (!program.starts_with("/")) {
                        auto [found, err] = gopp::os::exec::LookPath(program);
                        program = err ? std::string() : std::string(found.view());
                    }
                    if (!program.empty()) programs->emplace(name, program);
                }
            }
        }
        l.program = [programs](const std::string& test) {
            auto it = programs->find(test);
            return it == programs->end() ? std::string() : it->second;
        };
    }
    for (const auto& name : job.hosts) {
        auto h = host(req.workspace, name, *req.config);
        if (auto* e = std::get_if<std::string>(&h)) return std::format("{}: {}", req.name, *e);
        const Host& hh = std::get<Host>(h);
        l.programs.emplace_back(hh.exe, "host." + name);
        if (name == "meson" && hh.interpreter) l.programs.emplace_back(*hh.interpreter, meson::InterpreterPlaceholder);
    }
    if (srcdir->producer.empty()) {
        const std::string base = req.workspace.empty() ? root_ : slash(root_, req.workspace);
        const std::string dir = srcdir->text.empty() || srcdir->text == "." ? base : slash(base, srcdir->text);
        l.source = [dir](const std::string& rel) { return exists(slash(dir, rel)); };
    } else {
        auto files = artifactFiles(srcdir->producer);
        std::string base = srcdir->text.ends_with("/") || srcdir->text.empty() ? srcdir->text : srcdir->text + "/";
        l.source = [files, base](const std::string& rel) {
            if (files->contains(base + rel)) return true;
            auto it = files->lower_bound(base + rel + "/");
            return it != files->end() && it->starts_with(base + rel + "/");
        };
    }
    return cmake::testrun::CreatedJobs(job, l);
}

RunResult Executor::runReport(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    // ---- the fingerprint: the reports it merges, by the fingerprints of
    // the suite jobs that wrote them, and the report it writes (CXX-008).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.task = req.FingerprintTask();
    // A suite job's, go.test job's or rust.test job's coverage data aren't
    // a report (COVERAGE-001).
    std::vector<dsl::Value> reportInputs;
    for (const auto& in : job.inputs) {
        if (job.kind == "googletest.report" && !in.text.ends_with(".xml")) continue;
        if ((job.kind == "go.report" || job.kind == "rust.report") && in.text.ends_with(".cov")) continue;
        reportInputs.push_back(in);
    }
    // rule.cmake.test's and rule.meson.test's: the kept listing, which
    // names the tests that got no job (CMAKE-003 rule 9).
    const bool testReport = cmake::testrun::IsReport(job.kind);
    for (const auto& in : reportInputs) {
        if (in.producer.empty()) {
            res.error = std::format("{}: {} isn't the report of a suite job", req.name, in.text);
            return res;
        }
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(in.producer), in.text});
    }
    // After a failure: what it gets of a producer that didn't succeed
    // (ENGINE-018 rule 5).
    auto kept = [&](const std::string& producer) -> const std::optional<std::string>* {
        if (!req.after_failure) return nullptr;
        auto it = req.after_failure->find(producer);
        return it == req.after_failure->end() ? nullptr : &it->second;
    };
    inf.outputs = job.outputs;
    inf.caps = job.caps;  // SANDBOX-004
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (!req.after_failure && (req.inspect ? cache_.Contains(fp) : cache_.Has(fp))) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    if (job.outputs.size() != 1) {
        res.error = std::format("{}: the job writes one report", req.name);
        return res;
    }

    // ---- the merge, outside any sandbox, on the CPUs it declares (DSL-014),
    // taken before it is staged (ENGINE-005).
    CpuGrant grant = AcquireCpus(cpus_, build_cpus_.get(), job.resources.cpus, std::chrono::seconds(60), jobserver_.get(), req.abandon);
    CpusToCaller toCaller{req, grant};  // ENGINE-003 rule 8
    CpusCounted counted = countCpus(req, grant);  // DIST-001 rule 26
    // Cancelled while it waited for them (ENGINE-003): never staged.
    if (req.abandon && req.abandon()) {
        res.cancelled = true;
        return res;
    }
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    const std::string after = req.after_failure ? ", after a failure" : "";  // ENGINE-018 rule 5
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start) + after, ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    std::vector<std::string> reports;
    for (std::size_t k = 0; k < reportInputs.size(); ++k) {
        const auto& in = reportInputs[k];
        std::string file = slash(slash(stage, "tmp"), std::to_string(k));
        if (const auto* from = kept(in.producer)) {
            // A report it doesn't get, as a crashed suite's, is left out.
            if (!*from || !isRegular(slash(**from, in.text))) continue;
            auto text = readWhole(slash(**from, in.text));
            if (!text) return failed(std::format("can't read {}", slash(**from, in.text)));
            reports.push_back(std::move(*text));
            continue;
        }
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(in.producer)), in.text, file)) return failed(*e);
        auto text = readWhole(file);
        if (!text) return failed(std::format("can't read {}", file));
        reports.push_back(std::move(*text));
    }
    if (testReport) {
        // The kept listing is no report: the tests it names that got no job
        // are skipped test cases.
        std::vector<std::string> plain;
        std::size_t r = 0;
        for (const auto& in : reportInputs) {
            if (const auto* from = kept(in.producer); from && (!*from || !isRegular(slash(**from, in.text)))) continue;  // left out above
            if (r >= reports.size()) break;
            if (in.text.ends_with(cmake::testrun::KeptListingExt)) {
                auto skipped = cmake::testrun::NotRun(job.kind, reports[r]);
                if (!skipped.empty()) plain.push_back(cmake::testrun::SkippedReport(cmake::testrun::ToolOf(job.kind), skipped));
            } else {
                plain.push_back(std::move(reports[r]));
            }
            ++r;
        }
        reports = std::move(plain);
    }
    std::string merged;
    if (auto e = cxx::googletest::MergeReports(reports, merged, testReport ? job.kind.substr(0, job.kind.find('.')) + ".test job" : job.kind == "go.report" ? "go.test job" : job.kind == "rust.report" ? "rust.test job" : job.kind == "pytest.report" ? "pytest.test job" : job.kind == "java.report" ? "java.test job" : job.kind == "lint.report" ? "lint.run job" : "suite job")) return failed(*e);
    writeText(slash(slash(stage, "out"), job.outputs.front()), merged);
    // After a failure, its report goes only into session artifacts
    // (ENGINE-018 rule 5, CACHE-INV-002).
    if (req.after_failure) {
        if (req.session_out) req.session_out(slash(stage, "out"));
        print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start) + after, ""));
        return res;
    }
    if (auto e = cache_.Store(fp, slash(stage, "out"), {job.outputs.front()}, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runCoverageReport(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto strings = [&](const char* name) {
        std::vector<std::string> out;
        if (auto it = job.fields.find(name); it != job.fields.end()) {
            for (const auto& v : it->second.items) out.push_back(v.Plain());
        }
        return out;
    };
    const std::vector<std::string> exclude = strings("exclude");
    // ---- the fingerprint (COVERAGE-001 rule 15): the data it merges, by
    // the fingerprints of the jobs that wrote them, the sources it shows,
    // coverage.exclude, and where its workspace and those it includes are.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.task = req.FingerprintTask();
    std::vector<dsl::Value> data;
    std::vector<std::string> sources;
    for (const auto& in : job.inputs) {
        if (!in.producer.empty()) {
            // A test job's data file, or a coverage artifact's data/; of
            // the suite jobs that a listing created, only their data.
            if (!in.text.ends_with(".cov") && !in.text.ends_with("/")) continue;
            auto it = req.producers.find(in.producer);
            if (it == req.producers.end()) {
                res.error = std::format("{}: {} isn't another job's output", req.name, in.text);
                return res;
            }
            inf.generated.push_back(ident::GeneratedInput{it->second, in.text});
            data.push_back(in);
            continue;
        }
        auto id = ident::IdentifyFile(root, in.text, &index_);
        if (auto* e = std::get_if<std::string>(&id)) {
            res.error = std::format("{}: the source {}", req.name, *e);
            return res;
        }
        inf.inputs.push_back(std::get<ident::FileId>(id));
        sources.push_back(in.text);
    }
    auto arg = [&](std::vector<std::string> parts) {
        ident::Arg a;
        for (auto& p : parts) a.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(a));
    };
    for (const auto& e : exclude) arg({"exclude", e});
    arg({"workspace", req.workspace});
    for (const auto& w : req.included_workspaces) arg({"included", w});
    inf.outputs = job.outputs;
    inf.caps = job.caps;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the merge and the report, outside any sandbox, on the CPUs it
    // declares (rule 18, DSL-014), taken before it is staged (ENGINE-005).
    CpuGrant grant = AcquireCpus(cpus_, build_cpus_.get(), job.resources.cpus, std::chrono::seconds(60), jobserver_.get(), req.abandon);
    CpusToCaller toCaller{req, grant};  // ENGINE-003 rule 8
    CpusCounted counted = countCpus(req, grant);  // DIST-001 rule 26
    if (req.abandon && req.abandon()) {
        res.cancelled = true;
        return res;
    }
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    // Merged in the order of their fingerprints: the merge doesn't depend
    // on it (rule 8), and the data the job writes don't either.
    coverage::Data merged;
    for (std::size_t k = 0; k < data.size(); ++k) {
        const auto& in = data[k];
        const std::string file = slash(slash(stage, "tmp"), std::to_string(k));
        const std::string from = in.text.ends_with("/") ? in.text + coverage::DataFile : in.text;
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(in.producer)), from, file)) return failed(*e);
        auto text = readWhole(file);
        if (!text) return failed(std::format("can't read {}", from));
        auto d = coverage::Decode(*text);
        if (auto* e = std::get_if<std::string>(&d)) return failed(std::format("the coverage data {}: {}", from, *e));
        coverage::Merge(merged, std::get<coverage::Data>(d));
    }
    const std::string out = slash(stage, "out");
    os::MkdirAll(slash(out, "data"), 0777);
    writeText(slash(slash(out, "data"), coverage::DataFile), coverage::Encode(merged));
    // The report: the files of its workspace, with their sources as the
    // job read them (rules 11 to 14).
    const coverage::Data listed = coverage::Listed(merged, req.workspace, req.included_workspaces, exclude);
    std::set<std::string> declared(sources.begin(), sources.end());
    auto source = [&](const std::string& rel) -> std::optional<std::string> {
        // A source by its path relative to the job's workspace root.
        if (!declared.contains(rel)) return std::nullopt;
        return readWhole(slash(root, rel));
    };
    for (const auto& [rel, text] : coverage::Report(listed, source)) {
        const std::string at = slash(slash(out, "html"), rel);
        os::MkdirAll(parentPath(at), 0777);
        writeText(at, text);
    }
    std::vector<std::string> files;
    if (auto err = treeEntries(out, out, false, files)) return failed(std::format("the report can't be read: {}", errText(err)));
    std::sort(files.begin(), files.end());
    if (auto e = cache_.Store(fp, out, files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runOciPull(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    const std::string platform = req.config ? req.config->attrs.at("os").Plain() + "/" + req.config->attrs.at("arch").Plain() : std::string();
    auto checked = oci::CheckPull(job.fields, req.task, platform);
    if (auto* e = std::get_if<oci::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const oci::PullJob& pj = std::get<oci::PullJob>(checked);

    // ---- the fingerprint: image, digest and platform, and the files it
    // writes, but not name: one pull serves every task that names the image
    // differently (DOCKER-002, IDENT-INV-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    for (const auto& field : oci::PullInfluences(pj)) {
        ident::Arg arg;
        for (const auto& part : field) arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    if (job.outputs.size() != 2) {
        res.error = std::format("{}: the job writes an archive and a digest", req.name);
        return res;
    }

    // ---- the requests, outside any sandbox and without CPUs (ENGINE-005):
    // no job gets network access.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}\npull: {}@{} for {}", req.name, pj.image, pj.digest, pj.platform));
    std::variant<std::string, std::string> pulled;
    {
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        pulled = oci::Pull(pj, slash(slash(stage, "out"), job.outputs[0]), slash(stage, "tmp"), o);
    }
    if (pulled.index() == 1) return failed(std::get<1>(pulled));
    writeText(slash(slash(stage, "out"), job.outputs[1]), std::get<0>(pulled) + "\n");
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), {job.outputs[0], job.outputs[1]}, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runPatch(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = patch::Check(job.fields, req.task);
    if (auto* e = std::get_if<patch::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const patch::Job& pj = std::get<patch::Job>(checked);
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    auto producerOf = [&](const dsl::Value& v) -> const ident::Digest* {
        auto it = req.producers.find(v.producer);
        return it == req.producers.end() ? nullptr : &it->second;
    };

    // ---- the fingerprint: the content of each patch file and its order,
    // strip, and the files of dir, identified as any job input; neither the
    // task, its parameters nor the target (PATCH-001, IDENT-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    text1({"strip", std::to_string(pj.strip)});
    for (const auto& p : pj.patches) {
        if (!p.producer.empty()) {
            const ident::Digest* d = producerOf(p);
            if (!d) return failNow(std::format("the patch file {} isn't another job's output", p.text));
            inf.generated.push_back(ident::GeneratedInput{*d, p.text});
            text1({"patch", ident::Hex(*d), p.text});
            continue;
        }
        auto id = ident::IdentifyFile(root, p.text, &index_);
        if (auto* e = std::get_if<std::string>(&id)) return failNow(std::format("the patch file {}", *e));
        text1({"patch", ident::Hex(std::get<ident::FileId>(id).content)});
    }
    if (!pj.dir.producer.empty()) {
        const ident::Digest* d = producerOf(pj.dir);
        if (!d) return failNow(std::format("the directory {} isn't another job's output", pj.dir.text));
        inf.generated.push_back(ident::GeneratedInput{*d, pj.dir.text});
    } else {
        // Its files and symbolic links, a link by its own path and never
        // followed (CACHE-004), and its empty directories (CACHE-005),
        // without the output directory .jolt.
        const std::string base = pj.dir.text.empty() ? root : slash(root, pj.dir.text);
        if (!isDirectory(base)) return failNow(std::format("the directory {} doesn't exist", pj.dir.text.empty() ? "." : pj.dir.text));
        std::optional<std::string> failure;
        auto walked = filepath::WalkDir(base, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            const std::string p(at);
            if (p == base) return nullptr;
            if (d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
            std::string rel = relativeTo(p, root);
            const os::FileMode t = d->Type();
            if (t.IsRegular() || (t & os::ModeSymlink)) {
                auto id = ident::IdentifyFile(root, rel, &index_);
                if (auto* e = std::get_if<std::string>(&id)) {
                    failure = std::format("the input {}", *e);
                    return filepath::SkipAll;
                }
                inf.inputs.push_back(std::get<ident::FileId>(id));
            } else if (cache::IsEmptyDirectory(p)) {
                ident::FileId dir;
                dir.path = rel;
                dir.directory = true;
                inf.inputs.push_back(std::move(dir));
            }
            return nullptr;
        });
        if (failure) return failNow(*failure);
        if (walked) return failNow(std::format("the directory {} can't be read: {}", pj.dir.text, errText(walked)));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the copy and the patches, outside any sandbox and without a
    // command or CPUs: everything is written below the job's own stage.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    const std::string tree = slash(slash(stage, "out"), "tree");
    os::MkdirAll(tree, 0777);
    if (!pj.dir.producer.empty()) {
        std::string below = pj.dir.text.empty() || pj.dir.text.ends_with('/') ? pj.dir.text : pj.dir.text + "/";
        if (auto e = cache_.ExtractFile(ident::Hex(*producerOf(pj.dir)), below, tree)) return failed(*e);
    } else {
        const std::string base = pj.dir.text.empty() ? root : slash(root, pj.dir.text);
        std::optional<std::string> failure;
        auto walked = filepath::WalkDir(base, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            const std::string p(at);
            if (p == base) return nullptr;
            if (d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
            const std::string to = slash(tree, relativeTo(p, base));
            const os::FileMode t = d->Type();
            std::string why;
            if (t.IsDir()) {
                if (auto e = os::MkdirAll(to, 0777)) why = errText(e);
            } else if (t & os::ModeSymlink) {
                auto [target, lerr] = filepath::Readlink(p);
                if (lerr) why = errText(lerr);
                else if (auto lec = cache::PlaceLink(target.str(), to)) why = lec.message();
            } else if (t.IsRegular()) {
                if (auto e = copyFile(p, to, true)) {
                    why = errText(e);
                } else if (auto [info, ierr] = d->Info(); !ierr) {
                    if (auto ce = os::Chmod(to, info->Mode().Perm() | 0200)) why = errText(ce);
                }
            }
            if (!why.empty()) {
                failure = std::format("{} can't be copied: {}", relativeTo(p, root), why);
                return filepath::SkipAll;
            }
            return nullptr;
        });
        if (failure) return failed(*failure);
        if (walked) return failed(std::format("the directory {} can't be copied: {}", pj.dir.text, errText(walked)));
    }
    std::vector<std::string> notes;
    for (std::size_t k = 0; k < pj.patches.size(); ++k) {
        const dsl::Value& p = pj.patches[k];
        std::string file = slash(root, p.text);
        if (!p.producer.empty()) {
            file = slash(slash(stage, "tmp"), std::format("patch-{}", k));
            if (auto e = cache_.ExtractFile(ident::Hex(*producerOf(p)), p.text, file)) return failed(*e);
        }
        auto text = readWhole(file);
        if (!text) return failed(std::format("the patch file {} can't be read", p.text));
        auto parsed = patch::Parse(*text);
        if (auto* e = std::get_if<patch::ParseError>(&parsed)) return failed(std::format("{}:{}: {}", p.text, e->line, e->message));
        auto applied = patch::Apply(std::get<std::vector<patch::FilePatch>>(parsed), p.text, pj.strip, tree);
        if (auto* e = std::get_if<std::string>(&applied)) return failed(*e);
        for (auto& n : std::get<patch::Applied>(applied).notes) notes.push_back(std::move(n));
    }
    // Its files, symbolic links (CACHE-004) and empty directories (CACHE-005).
    std::vector<std::string> files;
    if (auto err = treeEntries(tree, slash(stage, "out"), true, files)) return failed(std::format("the patched tree can't be read: {}", errText(err)));
    if (files.empty()) files.push_back("tree");  // an empty tree/ (CACHE-005)
    std::sort(files.begin(), files.end());
    std::string output;
    for (const auto& n : notes) output += n + "\n";
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, output)) return failed(*e);
    {
        // Its line and its notes; --mute leaves out the notes of a job that
        // succeeded (ENGINE-006 rule 31).
        const std::string took = seconds(std::chrono::steady_clock::now() - start);
        if (!job_lines_) {
            print_(report("succeeded", req.name, took, output));
        } else {
            const std::string line = report("succeeded", req.name, took, "");
            std::vector<sandbox::OutputPart> parts;
            if (!output.empty()) parts.push_back({output, false});
            job_lines_(line, line, parts, true);
        }
    }
    return res;
}

std::variant<std::pair<std::vector<files::Item>, bool>, std::string> Executor::outputEntries(const std::string& hex, const std::string& path) {
    using R = std::variant<std::pair<std::vector<files::Item>, bool>, std::string>;
    auto a = cache_.Read(hex);
    if (auto* e = std::get_if<std::string>(&a)) return R(std::in_place_index<1>, *e);
    std::string base = path;
    while (base.ends_with('/')) base.pop_back();
    std::vector<files::Item> out;
    bool dir = base.empty(), found = base.empty();
    for (const auto& e : std::get<cache::Artifact>(a).files) {
        std::string rel;
        if (!base.empty() && e.path == base) {
            found = true;
            if (e.IsDirectory()) {
                dir = true;  // an empty directory (CACHE-005)
                continue;
            }
        } else if (base.empty() || e.path.starts_with(base + "/")) {
            found = dir = true;
            rel = base.empty() ? e.path : e.path.substr(base.size() + 1);
        } else {
            continue;
        }
        files::Item i;
        i.path = rel;
        i.executable = e.executable;
        if (e.IsLink()) {
            i.kind = files::Item::Kind::link;
            i.target = e.link_target;
        } else if (e.IsDirectory()) {
            i.kind = files::Item::Kind::dir;
        }
        out.push_back(std::move(i));
    }
    if (!found) return R(std::in_place_index<1>, std::format("{} isn't in the output of the job that produces it", path));
    return R(std::in_place_index<0>, std::pair{std::move(out), dir});
}

std::optional<std::string> Executor::stageOciContext(const RunRequest& req, const oci::BuildJob& bj, const std::string& stage, bool ignoreGiven,
                                                     std::string& contextDir, std::vector<std::string>& listing, std::string& ignoreText) {
    const std::string hex = ident::Hex(req.producers.at(bj.context_output.producer));
    auto entries = outputEntries(hex, bj.context_output.text);
    if (auto* e = std::get_if<std::string>(&entries)) return std::format("the context {}", *e);
    if (!std::get<0>(entries).second) return std::format("the context {} isn't a directory", bj.context_output.text);
    std::string from = bj.context_output.text;
    while (from.ends_with('/')) from.pop_back();
    contextDir = slash(slash(stage, "tmp"), "jolt-context");
    os::MkdirAll(contextDir, 0777);
    if (auto e = from.empty() ? cache_.Extract(hex, contextDir) : cache_.ExtractFile(hex, from + "/", contextDir)) return *e;
    listing.clear();
    for (const auto& i : std::get<0>(entries).first) {
        if (i.kind != files::Item::Kind::dir) listing.push_back(i.path);
    }
    std::sort(listing.begin(), listing.end());
    // Its own .dockerignore, unless the Dockerfile has one (DOCKER-005).
    if (!ignoreGiven) {
        if (auto t = readWhole(slash(contextDir, ".dockerignore"))) ignoreText = *t;
    }
    if (!ignoreText.empty()) listing = oci::Unignored(listing, ignoreText);
    return std::nullopt;
}

std::shared_ptr<gopp::sync::Mutex> Executor::buildingOnce(const std::string& fp) {
    std::lock_guard lock(buildingMu_);
    auto& m = building_[fp];
    if (!m) m = std::make_shared<gopp::sync::Mutex>();
    return m;
}

RunResult Executor::runTree(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = files::CheckTree(job.fields, req.task);
    if (auto* e = std::get_if<files::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const files::TreeJob& tj = std::get<files::TreeJob>(checked);
    if (tj.layout) return runTreeLayout(req, root, *tj.layout);  // DSL-039
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    auto producerOf = [&](const dsl::Value& v) -> const ident::Digest* {
        auto it = req.producers.find(v.producer);
        return it == req.producers.end() ? nullptr : &it->second;
    };

    // ---- the fingerprint: each entry, by its destination and its source:
    // a workspace file by its path, content and executable flag, a
    // workspace directory by those of every file below it, and a path of
    // a job's output by that job's fingerprint and the path; neither the
    // task, its parameters nor the configuration (FILES-001 rule 9,
    // IDENT-001). What each workspace source places is found meanwhile.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    auto placedAt = [](const std::string& dest, const std::string& rel) { return dest == "." ? rel : rel.empty() ? dest : dest + "/" + rel; };
    std::vector<std::vector<files::Item>> placed(tj.entries.size());
    for (std::size_t k = 0; k < tj.entries.size(); ++k) {
        const files::TreeEntry& e = tj.entries[k];
        const dsl::Value& src = e.source;
        if (!src.producer.empty()) {
            const ident::Digest* d = producerOf(src);
            if (!d) return failNow(std::format("the source {} of \"{}\" isn't another job's output", src.text, e.dest));
            inf.generated.push_back(ident::GeneratedInput{*d, src.text});
            text1({"entry", e.dest, ident::Hex(*d), src.text});
            continue;
        }
        text1({"entry", e.dest, src.text});
        const std::string abs = src.text.empty() ? root : slash(root, src.text);
        auto type = typeOf(abs);
        if (!type) return failNow(std::format("the source \"{}\" of \"{}\" doesn't exist", src.text, e.dest));
        if (type->IsDir()) {
            // Its files and links, as glob("<dir>/**") finds them, without
            // the output directory .jolt and its empty directories (DSL-003).
            auto listed = files::ListDirectory(abs, false, true);
            if (auto* err = std::get_if<std::string>(&listed)) return failNow(*err);
            for (auto& i : std::get<std::vector<files::Item>>(listed)) {
                if (i.kind == files::Item::Kind::dir) continue;
                auto id = ident::IdentifyFile(root, src.text.empty() ? i.path : src.text + "/" + i.path, &index_);
                if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
                inf.inputs.push_back(std::get<ident::FileId>(id));
                i.path = placedAt(e.dest, i.path);
                i.key = e.dest;
                placed[k].push_back(std::move(i));
            }
            continue;
        }
        if (e.dest == ".") return failNow(std::format("the destination \".\" places a directory's contents, and its source \"{}\" isn't a directory", src.text));
        auto id = ident::IdentifyFile(root, src.text, &index_);
        if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
        const ident::FileId& fid = std::get<ident::FileId>(id);
        files::Item i;
        i.path = e.dest;
        i.key = e.dest;
        i.from = abs;
        i.executable = fid.executable;
        if (fid.link_target) {
            i.kind = files::Item::Kind::link;
            i.target = *fid.link_target;
        }
        inf.inputs.push_back(fid);
        placed[k].push_back(std::move(i));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    // Once per fingerprint in a build (FILES-001-S09).
    const auto once = buildingOnce(fp);
    std::lock_guard building(*once);
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }

    // ---- the layout, outside any sandbox and without a command or CPUs
    // (FILES-001 rule 8): everything is written below the job's own stage.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    // What each source of a job's output places: every file, link and
    // empty directory below a directory (CACHE-004, CACHE-005).
    std::vector<bool> isDir(tj.entries.size(), false);
    for (std::size_t k = 0; k < tj.entries.size(); ++k) {
        const files::TreeEntry& e = tj.entries[k];
        if (e.source.producer.empty()) continue;
        auto listed = outputEntries(ident::Hex(*producerOf(e.source)), e.source.text);
        if (auto* err = std::get_if<std::string>(&listed)) return failed(std::format("the source of \"{}\": {}", e.dest, *err));
        auto& [items, dir] = std::get<0>(listed);
        isDir[k] = dir;
        if (!dir && e.dest == ".") {
            return failed(std::format("the destination \".\" places a directory's contents, and its source {} is a file", e.source.text));
        }
        for (auto& i : items) {
            i.path = placedAt(e.dest, i.path);
            i.key = e.dest;
            placed[k].push_back(std::move(i));
        }
        // An empty directory as the source: the directory itself.
        if (dir && items.empty() && e.dest != ".") {
            files::Item i;
            i.path = e.dest;
            i.kind = files::Item::Kind::dir;
            i.key = e.dest;
            placed[k].push_back(std::move(i));
        }
    }
    std::vector<files::Item> all;
    for (auto& p : placed) all.insert(all.end(), p.begin(), p.end());
    if (auto c = files::FindConflict(all)) return failed(files::ConflictMessage(*c));
    if (auto bad = files::BadLink(all)) return failed(*bad);
    const std::string tree = slash(slash(stage, "out"), "tree");
    os::MkdirAll(tree, 0777);
    for (std::size_t k = 0; k < tj.entries.size(); ++k) {
        const files::TreeEntry& e = tj.entries[k];
        const std::string to = e.dest == "." ? tree : slash(tree, e.dest);
        if (!e.source.producer.empty()) {
            const std::string hex = ident::Hex(*producerOf(e.source));
            std::string from = e.source.text;
            while (from.ends_with('/')) from.pop_back();
            if (isDir[k]) {
                os::MkdirAll(to, 0777);
                if (auto err = from.empty() ? cache_.Extract(hex, to) : cache_.ExtractFile(hex, from + "/", to)) return failed(*err);
            } else {
                os::MkdirAll(filepath::Dir(to).str(), 0777);
                if (auto err = cache_.ExtractFile(hex, from, to)) return failed(*err);
            }
            continue;
        }
        for (const auto& i : placed[k]) {
            const std::string at = slash(tree, i.path);
            os::MkdirAll(filepath::Dir(at).str(), 0777);
            std::string why;
            if (i.kind == files::Item::Kind::link) {
                if (auto lec = cache::PlaceLink(i.target, at)) why = lec.message();
            } else if (auto err = copyFile(i.from, at, true)) {
                why = errText(err);
            } else if (auto [info, ierr] = os::Stat(at); !ierr) {
                if (auto ce = os::Chmod(at, info->Mode().Perm() | 0200)) why = errText(ce);
            }
            if (!why.empty()) return failed(std::format("{} can't be placed at {}: {}", relativeTo(i.from, root), i.path, why));
        }
    }
    // Its files, symbolic links (CACHE-004) and empty directories (CACHE-005).
    std::vector<std::string> outFiles;
    if (auto err = treeEntries(tree, slash(stage, "out"), true, outFiles)) return failed(std::format("the tree can't be read: {}", errText(err)));
    if (outFiles.empty()) outFiles.push_back("tree");  // an empty tree/ (CACHE-005)
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, slash(stage, "out"), outFiles, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runTreeLayout(const RunRequest& req, const std::string& root, const std::vector<dsl::LayoutEntry>& entries) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };

    // ---- the fingerprint: each element's place and source, a workspace
    // source by its files' paths, contents and executable flags, a source
    // of a job's output by that job's fingerprint and the path (DSL-039
    // rule 5, FILES-001 rule 9, IDENT-001). The workspace sources' files
    // are found meanwhile.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    std::vector<std::string> hexes(entries.size());
    // Each element's files, links and directories: by their paths below its
    // source (a workspace source's), or in its job's output.
    struct Found {
        std::string path;  // in the workspace, or in the job's output
        files::Item item;
    };
    std::vector<std::vector<Found>> found(entries.size());
    for (std::size_t k = 0; k < entries.size(); ++k) {
        const dsl::LayoutEntry& e = entries[k];
        const char* kind = e.kind == dsl::LayoutEntry::Kind::under ? "under" : e.kind == dsl::LayoutEntry::Kind::as ? "as" : "default";
        const dsl::Value& src = e.source;
        if (!src.producer.empty()) {
            auto it = req.producers.find(src.producer);
            if (it == req.producers.end()) return failNow(std::format("the source {} isn't another job's output", dsl::SourceText(e)));
            hexes[k] = ident::Hex(it->second);
            inf.generated.push_back(ident::GeneratedInput{it->second, e.pattern ? dsl::PatternDir(e) : src.text});
        }
        ident::Arg arg;
        for (std::string p : {std::string(e.pattern ? "pattern" : "layout"), std::string(kind), e.dest, std::to_string(e.strip), hexes[k], src.text}) {
            arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        }
        inf.run.push_back(std::move(arg));
        if (!src.producer.empty()) continue;
        const std::string abs = src.text.empty() ? root : slash(root, src.text);
        auto type = typeOf(abs);
        if (!type) return failNow(std::format("the source \"{}\" doesn't exist", dsl::SourceText(e)));
        if (type->IsDir()) {
            // Its files and links, as glob("<dir>/**") finds them, without
            // the output directory .jolt and its empty directories (DSL-003).
            auto listed = files::ListDirectory(abs, false, true);
            if (auto* err = std::get_if<std::string>(&listed)) return failNow(*err);
            for (auto& i : std::get<std::vector<files::Item>>(listed)) {
                if (i.kind == files::Item::Kind::dir) continue;
                const std::string path = src.text.empty() ? i.path : src.text + "/" + i.path;
                auto id = ident::IdentifyFile(root, path, &index_);
                if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
                inf.inputs.push_back(std::get<ident::FileId>(id));
                found[k].push_back(Found{path, std::move(i)});
            }
            continue;
        }
        auto id = ident::IdentifyFile(root, src.text, &index_);
        if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
        const ident::FileId& fid = std::get<ident::FileId>(id);
        files::Item i;
        i.from = abs;
        i.executable = fid.executable;
        if (fid.link_target) {
            i.kind = files::Item::Kind::link;
            i.target = *fid.link_target;
        }
        inf.inputs.push_back(fid);
        found[k].push_back(Found{src.text, std::move(i)});
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    const auto once = buildingOnce(fp);
    std::lock_guard building(*once);
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }

    // ---- the layout, outside any sandbox and without a command or CPUs
    // (FILES-001 rule 8).
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    // The files of the sources of jobs' outputs: every file, link and
    // empty directory below a directory (CACHE-004, CACHE-005), a
    // pattern's those of its directory that match it (DSL-037 rule 3).
    for (std::size_t k = 0; k < entries.size(); ++k) {
        const dsl::LayoutEntry& e = entries[k];
        if (e.source.producer.empty()) continue;
        const std::string listedAt = e.pattern ? dsl::PatternDir(e) : e.source.text;
        auto listed = outputEntries(hexes[k], listedAt);
        if (auto* err = std::get_if<std::string>(&listed)) return failed(*err);
        auto& [items, dir] = std::get<0>(listed);
        std::string base = listedAt;
        while (base.ends_with('/')) base.pop_back();
        for (auto& i : items) {
            const std::string path = !dir ? base : base.empty() ? i.path : i.path.empty() ? base : base + "/" + i.path;
            if (e.pattern && (i.kind == files::Item::Kind::dir || !dsl::GlobMatch(e.source.text, path))) continue;
            found[k].push_back(Found{path, std::move(i)});
        }
        // An empty directory as the source: the directory itself.
        if (dir && items.empty() && !e.pattern) {
            files::Item i;
            i.kind = files::Item::Kind::dir;
            found[k].push_back(Found{base, std::move(i)});
        }
    }
    // Each at its place; two at one place conflict (FILES-001 rule 5,
    // DSL-037 rule 7).
    std::vector<files::Item> all;
    std::vector<std::pair<std::size_t, std::string>> origin;  // the element and the path of each of all
    for (std::size_t k = 0; k < entries.size(); ++k) {
        for (auto& f : found[k]) {
            auto at = dsl::PlaceOf(entries[k], f.path);
            if (at.index() != 0) return failed(std::get<1>(at));
            std::string place = std::get<0>(at);
            if (place.empty()) continue;  // the root itself
            f.item.path = place;
            f.item.key = dsl::SourceText(entries[k]);
            all.push_back(f.item);
            origin.emplace_back(k, f.path);
        }
    }
    if (auto c = files::FindConflict(all)) return failed(files::ConflictMessage(*c));
    if (auto bad = files::BadLink(all)) return failed(*bad);
    const std::string tree = slash(slash(stage, "out"), "tree");
    os::MkdirAll(tree, 0777);
    for (std::size_t n = 0; n < all.size(); ++n) {
        const files::Item& i = all[n];
        const auto& [k, path] = origin[n];
        const std::string at = slash(tree, i.path);
        if (i.kind == files::Item::Kind::dir) {
            os::MkdirAll(at, 0777);
            continue;
        }
        os::MkdirAll(filepath::Dir(at).str(), 0777);
        std::string why;
        if (i.kind == files::Item::Kind::link) {
            if (auto lec = cache::PlaceLink(i.target, at)) why = lec.message();
        } else if (!entries[k].source.producer.empty()) {
            if (auto err = cache_.ExtractFile(hexes[k], path, at)) why = *err;
        } else if (auto err = copyFile(i.from, at, true)) {
            why = errText(err);
        } else if (auto [info, ierr] = os::Stat(at); !ierr) {
            if (auto ce = os::Chmod(at, info->Mode().Perm() | 0200)) why = errText(ce);
        }
        if (!why.empty()) return failed(std::format("{} can't be placed at {}: {}", path, i.path, why));
    }
    // Its files, symbolic links (CACHE-004) and empty directories (CACHE-005).
    std::vector<std::string> outFiles;
    if (auto err = treeEntries(tree, slash(stage, "out"), true, outFiles)) return failed(std::format("the tree can't be read: {}", errText(err)));
    if (outFiles.empty()) outFiles.push_back("tree");  // an empty tree/ (CACHE-005)
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, slash(stage, "out"), outFiles, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runLayout(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    auto checked = dsl::EntriesOf(job.fields);
    if (auto* e = std::get_if<std::string>(&checked)) return failNow(*e);
    const auto& entries = std::get<std::vector<dsl::LayoutEntry>>(checked);

    // ---- the fingerprint: the fingerprints of the jobs that produce the
    // placed files, and the layout, each source and its place (DSL-037
    // rule 5, IDENT-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    std::vector<std::string> hexes;
    // The files of each workspace source, which a layout param's value
    // passed to the export block may place (DSL-039 rule 4): by their
    // workspace paths, each with its content's path on this machine.
    std::map<std::size_t, std::vector<std::pair<std::string, files::Item>>> workspace;
    for (std::size_t k = 0; k < entries.size(); ++k) {
        const dsl::LayoutEntry& e = entries[k];
        if (e.source.producer.empty()) {
            const char* kind = e.kind == dsl::LayoutEntry::Kind::under ? "under" : e.kind == dsl::LayoutEntry::Kind::as ? "as" : "default";
            hexes.emplace_back();
            ident::Arg arg;
            for (std::string p : {std::string("workspace"), std::string(kind), e.dest, std::to_string(e.strip), e.source.text}) {
                arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
            }
            inf.run.push_back(std::move(arg));
            const std::string abs = e.source.text.empty() ? root : slash(root, e.source.text);
            auto type = typeOf(abs);
            if (!type) return failNow(std::format("the source \"{}\" doesn't exist", dsl::SourceText(e)));
            std::vector<std::pair<std::string, files::Item>> found;
            if (type->IsDir()) {
                auto listed = files::ListDirectory(abs, false, true);
                if (auto* err = std::get_if<std::string>(&listed)) return failNow(*err);
                for (auto& i : std::get<std::vector<files::Item>>(listed)) {
                    if (i.kind != files::Item::Kind::dir) found.emplace_back(e.source.text.empty() ? i.path : e.source.text + "/" + i.path, std::move(i));
                }
            } else {
                files::Item i;
                i.from = abs;
                found.emplace_back(e.source.text, std::move(i));
            }
            for (auto& [path, i] : found) {
                auto id = ident::IdentifyFile(root, path, &index_);
                if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
                const ident::FileId& fid = std::get<ident::FileId>(id);
                i.executable = fid.executable;
                if (fid.link_target) {
                    i.kind = files::Item::Kind::link;
                    i.target = *fid.link_target;
                }
                inf.inputs.push_back(fid);
            }
            workspace[k] = std::move(found);
            continue;
        }
        auto it = req.producers.find(e.source.producer);
        if (it == req.producers.end()) return failNow(std::format("the source {} isn't another job's output", dsl::SourceText(e)));
        inf.generated.push_back(ident::GeneratedInput{it->second, e.pattern ? dsl::PatternDir(e) : e.source.text});
        const char* kind = e.kind == dsl::LayoutEntry::Kind::under ? "under" : e.kind == dsl::LayoutEntry::Kind::as ? "as" : "default";
        hexes.push_back(ident::Hex(it->second));
        ident::Arg arg;
        for (std::string p : {std::string(e.pattern ? "pattern" : "entry"), std::string(kind), e.dest, std::to_string(e.strip), hexes.back(), e.source.text}) {
            arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        }
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    const auto once = buildingOnce(fp);
    std::lock_guard building(*once);
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }

    // ---- the layout, without a command, a sandbox or CPUs: each file at
    // its place below the job's own stage.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    std::vector<std::pair<std::string, cache::LocalCache::Linked>> linked;
    // The hard links to the cache's files go with the stage; removed so,
    // their files' records keep their change times (CACHE-001 rule 11).
    struct Unlink {
        cache::LocalCache& cache;
        std::vector<std::pair<std::string, cache::LocalCache::Linked>>& linked;
        ~Unlink() {
            for (const auto& [hex, l] : linked) cache.RemovePlaced(hex, l);
        }
    } unlink{cache_, linked};
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    const std::string out = slash(stage, "out");
    struct Placed {
        std::size_t entry;
        std::string path;  // in its job's output
        files::Item item;
    };
    std::map<std::string, Placed> placed;  // by place
    std::set<std::string> placedDirs;      // made even when empty: the directories of patterns
    for (std::size_t k = 0; k < entries.size(); ++k) {
        const dsl::LayoutEntry& e = entries[k];
        if (auto w = workspace.find(k); w != workspace.end()) {
            for (const auto& [path, i] : w->second) {
                auto at = dsl::PlaceOf(e, path);
                if (at.index() != 0) return failed(std::get<1>(at));
                std::string place = std::get<0>(at);
                if (place.empty()) continue;
                auto [it, added] = placed.try_emplace(place, Placed{k, path, i});
                if (added || (it->second.path == path && hexes[it->second.entry].empty())) continue;
                return failed(std::format("{} is the place of both {} and {} in the artifact \"{}\"", place, it->second.path, path,
                                          job.fields.contains("artifact") ? job.fields.at("artifact").Plain() : std::string()));
            }
            continue;
        }
        // A pattern's files: those of the directory it starts with that
        // match it, none if none do (DSL-037 rule 3).
        const std::string listedAt = e.pattern ? dsl::PatternDir(e) : e.source.text;
        auto listed = outputEntries(hexes[k], listedAt);
        if (auto* err = std::get_if<std::string>(&listed)) return failed(*err);
        auto& [items, dir] = std::get<0>(listed);
        std::string base = listedAt;
        while (base.ends_with('/')) base.pop_back();
        if (e.pattern) {
            // The directory where dependents read its files, even when none
            // matches.
            if (const std::string at = dsl::SourcePlace(e); !at.empty()) {
                std::string d = at;
                while (d.ends_with('/')) d.pop_back();
                placedDirs.insert(d);
            }
        }
        for (auto& i : items) {
            const std::string path = !dir ? base : base.empty() ? i.path : i.path.empty() ? base : base + "/" + i.path;
            if (e.pattern && (i.kind == files::Item::Kind::dir || !dsl::GlobMatch(e.source.text, path))) continue;
            auto at = dsl::PlaceOf(e, path);
            if (at.index() != 0) return failed(std::get<1>(at));
            std::string place = std::get<0>(at);
            if (place.empty()) continue;  // the root itself
            auto [it, added] = placed.try_emplace(place, Placed{k, path, i});
            if (added) continue;
            const Placed& other = it->second;
            if (other.item.kind == files::Item::Kind::dir && i.kind == files::Item::Kind::dir) continue;
            if (hexes[other.entry] == hexes[k] && other.path == path) continue;  // the same file
            return failed(std::format("{} is the place of both {} and {} in the artifact \"{}\"", place, other.path, path,
                                      job.fields.contains("artifact") ? job.fields.at("artifact").Plain() : std::string()));
        }
    }
    // An empty directory can't hold what is placed below it.
    for (auto it = placed.begin(); it != placed.end();) {
        if (it->second.item.kind == files::Item::Kind::dir) {
            auto next = placed.lower_bound(it->first + "/");
            if (next != placed.end() && next->first.starts_with(it->first + "/")) {
                it = placed.erase(it);
                continue;
            }
        }
        ++it;
    }
    for (const auto& d : placedDirs) os::MkdirAll(slash(out, d), 0777);
    for (const auto& [place, p] : placed) {
        const std::string to = slash(out, place);
        const std::string& hex = hexes[p.entry];
        os::MkdirAll(filepath::Dir(to).str(), 0777);
        if (p.item.kind == files::Item::Kind::dir) {
            os::MkdirAll(to, 0777);
            continue;
        }
        // A symbolic link stays one, made anew (DSL-037 rule 8).
        if (p.item.kind == files::Item::Kind::link) {
            if (auto lec = cache::PlaceLink(p.item.target, to)) return failed(std::format("{} can't be placed at {}: {}", p.path, place, lec.message()));
            continue;
        }
        // A workspace file, copied (DSL-039 rule 4).
        if (hex.empty()) {
            if (auto err = copyFile(p.item.from.empty() ? slash(root, p.path) : p.item.from, to, true)) {
                return failed(std::format("{} can't be placed at {}: {}", p.path, place, errText(err)));
            }
            continue;
        }
        std::vector<cache::LocalCache::Linked> made;
        auto err = cache_.ExtractFile(hex, p.path, to, cache::LocalCache::Place::out, &made);
        for (auto& l : made) linked.emplace_back(hex, std::move(l));
        if (err) return failed(*err);
        // With a file, those its job added beside it, as the file a shared
        // library's soname names (AUTOTOOLS-001 rule 9), beside its place.
        for (const auto& a : AddedWith(cache_, hex, p.path)) {
            const std::string beside = slash(filepath::Dir(to).str(), fileName(a));
            if (exists(beside)) continue;
            made.clear();
            err = cache_.ExtractFile(hex, a, beside, cache::LocalCache::Place::out, &made);
            for (auto& l : made) linked.emplace_back(hex, std::move(l));
            if (err) return failed(*err);
        }
    }
    std::vector<std::string> outFiles;
    if (auto err = treeEntries(out, out, true, outFiles)) return failed(std::format("the layout can't be read: {}", errText(err)));
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, out, outFiles, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runEmbed(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    auto field = [&](const char* name) -> const dsl::Value* {
        auto it = job.fields.find(name);
        return it == job.fields.end() ? nullptr : &it->second;
    };
    std::vector<dsl::Value> files;
    if (const auto* f = field("files")) files.assign(f->items.begin(), f->items.end());
    std::vector<std::string> ids;
    if (const auto* f = field("ids")) {
        for (const auto& v : f->items) ids.push_back(v.Plain());
    }
    const std::string prefix = field("prefix") ? field("prefix")->Plain() : std::string();
    const std::string header = field("header") ? field("header")->Plain() : std::string("embed");
    // The cxx.embed_header job reads no embedded file and no toolchain: it
    // writes the header from the identifiers and header alone (rule 2).
    const bool headerJob = job.kind == "cxx.embed_header";
    if (!headerJob && ids.size() != files.size()) return failNow("its identifiers aren't set");

    // The toolchain's kind and version, which choose #embed or a byte
    // array (CXX-014 rule 3): a task's (DSL-016), whose version isn't
    // known, the image's in a configuration with a root (SANDBOX-008), or
    // the machine's.
    std::string kind, version;
    if (headerJob) {
    } else if (req.task_toolchain) {
        kind = req.task_toolchain->kind;
    } else {
        std::variant<Toolchain, std::string> tc = std::string();
        if (req.root) {
            auto r = rootOf(req);
            if (auto* e = std::get_if<std::string>(&r)) return failNow(*e);
            if (std::holds_alternative<std::monostate>(r)) {
                if (req.lookup_only) {
                    res.unknown = true;
                    return res;
                }
                return failNow(std::format("the image of its root task \"{}\" isn't in the local cache", req.root->task));
            }
            tc = rootToolchain(*req.config, *std::get<std::shared_ptr<const Root>>(r), req.root_toolchain ? &*req.root_toolchain : nullptr);
        } else {
            tc = toolchain(*req.config, req.own_toolchain);
        }
        if (auto* e = std::get_if<std::string>(&tc)) {
            if (req.root || (remoteToolchain_ && !req.own_toolchain)) return failNow(*e);
            res.error = *e;
            return res;
        }
        kind = std::get<Toolchain>(tc).spec.kind;
        version = std::get<Toolchain>(tc).spec.version;
    }
    const bool useEmbed = cxx::embed::UsesEmbed(kind, version);

    // ---- the fingerprint: the contents and identifiers of its files, a
    // workspace file by its path and content and a file of a job's output
    // by that job's fingerprint and its path; prefix, header, the
    // toolchain's kind and version, and its outputs (CXX-014 rule 8,
    // IDENT-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    // The cxx.embed_header job's: its identifiers, in their order, and
    // header (rule 8).
    if (headerJob) {
        text1({"header", header});
        std::vector<std::string> idArg = {"ids"};
        idArg.insert(idArg.end(), ids.begin(), ids.end());
        text1(std::move(idArg));
    } else {
        text1({"prefix", prefix});
        text1({"header", header});
        text1({"toolchain", kind, version});
    }
    for (std::size_t k = 0; !headerJob && k < files.size(); ++k) {
        const dsl::Value& f = files[k];
        if (!f.producer.empty()) {
            auto it = req.producers.find(f.producer);
            if (it == req.producers.end()) return failNow(std::format("the file {} isn't another job's output", f.text));
            inf.generated.push_back(ident::GeneratedInput{it->second, f.text});
            text1({"file", ids[k], ident::Hex(it->second), f.text});
            continue;
        }
        text1({"file", ids[k], f.text});
        auto id = ident::IdentifyFile(root, f.text, &index_);
        if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
        inf.inputs.push_back(std::get<ident::FileId>(id));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    const auto once = buildingOnce(fp);
    std::lock_guard building(*once);
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }

    // ---- the files, written outside any sandbox and without a command or
    // CPUs, below the job's own stage.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    std::vector<cxx::embed::File> contents;
    for (std::size_t k = 0; !headerJob && k < files.size(); ++k) {
        const dsl::Value& f = files[k];
        std::string from = slash(root, f.text);
        if (!f.producer.empty()) {
            // A file the job that produces it didn't produce fails the job,
            // naming the file (CXX-014 rule 5).
            from = slash(slash(stage, "tmp"), std::to_string(k));
            if (auto err = cache_.ExtractFile(ident::Hex(req.producers.at(f.producer)), f.text, from)) {
                return failed(std::format("the file {} of files isn't a file of its job's output: {}", f.String(), *err));
            }
        }
        auto [data, rerr] = os::ReadFile(from);
        if (rerr) return failed(std::format("the file {} of files can't be read: {}", f.producer.empty() ? f.text : f.String(), errText(rerr)));
        contents.push_back(cxx::embed::File{ids[k], std::string(gopp::asStringView(data))});
    }
    const std::string dirName = headerJob ? cxx::embed::HeaderDir : cxx::embed::Dir;
    const std::string dir = slash(slash(stage, "out"), dirName);
    os::MkdirAll(dir, 0777);
    std::vector<std::string> outFiles;
    auto write = [&](const std::string& rel, std::string_view text) {
        const std::string at = slash(dir, rel);
        os::MkdirAll(filepath::Dir(at).str(), 0777);
        writeText(at, text);
        outFiles.push_back(dirName + "/" + rel);
    };
    if (headerJob) write(header + ".h", cxx::embed::HeaderText(header, ids));
    else write(header + ".c", cxx::embed::SourceText(header, contents, useEmbed));
    // The copies #embed reads, if the job declares them.
    const std::string data0 = std::string(cxx::embed::Dir) + "/" + (ids.empty() ? std::string() : cxx::embed::CopyName(header, ids[0]));
    if (!headerJob && !ids.empty() && std::find(job.outputs.begin(), job.outputs.end(), data0) != job.outputs.end()) {
        for (const auto& c : contents) write(cxx::embed::CopyName(header, c.id), c.bytes);
    }
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, slash(stage, "out"), outFiles, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runArchive(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = files::CheckArchive(job.fields, req.task);
    if (auto* e = std::get_if<files::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const files::ArchiveJob& aj = std::get<files::ArchiveJob>(checked);
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    if (job.outputs.size() != 1) return failNow("the job writes one archive");

    // ---- the fingerprint: format, name and dir, a workspace directory by
    // the path relative to it, content and executable flag of every file
    // below it, and a directory of a job's output by that job's
    // fingerprint and the directory's path; neither the task, its
    // parameters nor the configuration (FILES-002 rule 8, IDENT-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    text1({"format", aj.format});
    text1({"name", aj.name});
    std::vector<files::Item> items;
    const ident::Digest* producer = nullptr;
    if (!aj.dir.producer.empty()) {
        auto it = req.producers.find(aj.dir.producer);
        if (it == req.producers.end()) return failNow(std::format("the directory {} isn't another job's output", aj.dir.text));
        producer = &it->second;
        inf.generated.push_back(ident::GeneratedInput{*producer, aj.dir.text});
        text1({"dir", ident::Hex(*producer), aj.dir.text});
    } else {
        const std::string abs = aj.dir.text.empty() ? root : slash(root, aj.dir.text);
        if (!isDirectory(abs)) return failNow(std::format("the directory {} doesn't exist", aj.dir.text.empty() ? "." : aj.dir.text));
        auto listed = files::ListDirectory(abs, false, true);
        if (auto* err = std::get_if<std::string>(&listed)) return failNow(*err);
        items = std::move(std::get<std::vector<files::Item>>(listed));
        for (const auto& i : items) {
            if (i.kind == files::Item::Kind::dir) continue;
            auto id = ident::IdentifyFile(root, aj.dir.text.empty() ? i.path : aj.dir.text + "/" + i.path, &index_);
            if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
            ident::FileId fid = std::get<ident::FileId>(id);
            fid.path = i.path;  // relative to dir
            inf.inputs.push_back(std::move(fid));
        }
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    const auto once = buildingOnce(fp);
    std::lock_guard building(*once);
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }

    // ---- the packing, outside any sandbox and without a command, on the
    // CPUs it declares, 1 (FILES-002 rule 7), taken before it is staged
    // (ENGINE-005).
    CpuGrant grant = AcquireCpus(cpus_, build_cpus_.get(), job.resources.cpus, std::chrono::seconds(60), jobserver_.get(), req.abandon);
    CpusToCaller toCaller{req, grant};  // ENGINE-003 rule 8
    CpusCounted counted = countCpus(req, grant);  // DIST-001 rule 26
    // Cancelled while it waited for them (ENGINE-003): never staged.
    if (req.abandon && req.abandon()) {
        res.cancelled = true;
        return res;
    }
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    if (producer) {
        // The directory, with its files, links and empty directories
        // (CACHE-004, CACHE-005), placed below the stage's tmp.
        const std::string hex = ident::Hex(*producer);
        auto listed = outputEntries(hex, aj.dir.text);
        if (auto* err = std::get_if<std::string>(&listed)) return failed(*err);
        if (!std::get<0>(listed).second) return failed(std::format("{} isn't a directory", aj.dir.text));
        std::string from = aj.dir.text;
        while (from.ends_with('/')) from.pop_back();
        const std::string dir = slash(slash(stage, "tmp"), "dir");
        os::MkdirAll(dir, 0777);
        if (auto err = from.empty() ? cache_.Extract(hex, dir) : cache_.ExtractFile(hex, from + "/", dir)) return failed(*err);
        auto again = files::ListDirectory(dir, true, false);
        if (auto* err = std::get_if<std::string>(&again)) return failed(*err);
        items = std::move(std::get<std::vector<files::Item>>(again));
    }
    const std::string name = job.outputs.front();
    if (auto e = files::WriteArchive(items, aj.format, slash(slash(stage, "out"), name))) return failed(*e);
    if (auto e = cache_.Store(fp, slash(stage, "out"), {name}, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

std::shared_ptr<download::Credentials> Executor::credentials() const {
    if (machine_) return MachineCredentials(*machine_);
    Machine fallback;
    fallback.name = machineName();
    return MachineCredentials(fallback);
}

std::vector<std::string> Executor::CredentialHosts(const RunRequest& req) const {
    if (!req.job) return {};
    const dsl::DeclaredJob& job = *req.job;
    auto field = [&](const char* name) {
        auto it = job.fields.find(name);
        return it == job.fields.end() ? std::string() : it->second.Plain();
    };
    std::vector<std::string> urls;
    if (job.kind == "http" || job.kind == "git") {
        urls.push_back(field("url"));
    } else if (job.kind == "go.modules") {
        auto checked = golang::CheckModules(job.fields, req.task);
        if (auto* mj = std::get_if<golang::ModulesJob>(&checked)) {
            auto proxied = golang::ProxyURL(mj->goproxy);
            if (auto* p = std::get_if<0>(&proxied)) urls.push_back(*p);
        }
    } else if (job.kind == "rust.crates") {
        urls.push_back(rust::CratesURL);
        auto checked = rust::CheckCrates(job.fields, req.task);
        if (auto* cj = std::get_if<rust::CratesJob>(&checked)) {
            const std::string root = req.workspace.empty() ? root_ : slash(root_, req.workspace);
            if (auto text = readWhole(slash(root, rust::CratesInput(*cj)))) {
                auto parsed = rust::ParseCargoLock(*text);
                if (auto* locked = std::get_if<std::vector<rust::LockedPackage>>(&parsed)) {
                    for (const auto& p : *locked) {
                        if (p.source.starts_with("sparse+")) urls.push_back(p.source.substr(7));
                    }
                }
            }
        }
    } else if (job.kind == "npm.packages") {
        // The job's registry (NODE-001 rule 4, DOWNLOAD-003 rule 7).
        auto registry = node::RegistryURL(field(node::RegistryField));
        if (auto* u = std::get_if<0>(&registry)) urls.push_back(*u);
    } else if (job.kind == "java.artifacts") {
        // The Maven repository (JAVA-001 rule 8).
        urls.push_back(java::RepositoryOf(field(java::RepositoryField)) + "/");
    } else if (job.kind == "dotnet.packages") {
        // The NuGet source, and the package base address its service index
        // names, read with the source host's credential (DOTNET-001 rule 9).
        // Only when this machine has a credential to offer; a source that
        // can't be read leaves its host alone, and the job fails where it
        // runs.
        const std::string source = field(dotnet::SourceField);
        urls.push_back(source);
        auto creds = credentials();
        if (source.starts_with("https://") && !creds->Entries().empty()) {
            auto [tmp, terr] = os::MkdirTemp("", "jolt-nuget-index-*");
            if (!terr) {
                download::Options o = http_;
                o.credentials = creds;
                if (auto base = dotnet::BaseAddressOf(source, slash(tmp.str(), "index.json"), o); base.index() == 0) urls.push_back(std::get<0>(base));
                (void)os::RemoveAll(tmp.str());
            }
        }
    } else if (job.kind == "python.wheels") {
        for (const auto& [n, lines] : job.files) {
            if (n != python::IndexFileName) continue;
            for (const auto& l : lines) urls.push_back(l.Plain());
        }
    }
    return credentials()->HostsOf(urls);
}

RunResult Executor::runLockfileFetch(const RunRequest& req, const std::string& root, const LockfileFetch& f) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };

    // ---- the fingerprint: the contents of the lock files and what else
    // the job names, not the sources they pin; neither the task, its
    // parameters nor the target, so that one fetch serves every
    // configuration (GO-003, RUST-003, IDENT-INV-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    for (const auto& field : f.influences) {
        ident::Arg arg;
        for (const auto& part : field) arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    for (const auto& p : f.inputs) {
        if (!isRegular(slash(root, p))) return failNow(std::format("{} doesn't exist", p));
        auto id = ident::IdentifyFile(root, p, &index_);
        if (auto* e = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *e));
        inf.inputs.push_back(std::get<ident::FileId>(id));
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the fetches, outside any sandbox and without a command or CPUs
    // (ENGINE-005): no job gets network access.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    const std::string dir = slash(slash(stage, "out"), f.dir);
    os::MkdirAll(dir, 0777);
    {
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        o.credentials = credentials();  // DOWNLOAD-003 rule 2
        if (auto e = f.fetch(dir, slash(stage, "tmp"), o)) {
            transfer.End();
            return failed(o.credentials->Redact(*e));
        }
    }
    // Its files, and an empty directory for nothing to fetch (CACHE-005).
    std::vector<std::string> files;
    if (auto err = treeEntries(dir, slash(stage, "out"), false, files)) return failed(std::format("{} can't be read: {}", f.dir, errText(err)));
    if (files.empty()) files.push_back(f.dir);
    std::sort(files.begin(), files.end());
    if (stop.Stopped()) return failed("cancelled");
    if (auto e = cache_.Store(fp, slash(stage, "out"), files, "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runGoModules(const RunRequest& req, const std::string& root) {
    const dsl::DeclaredJob& job = *req.job;
    auto checked = golang::CheckModules(job.fields, req.task);
    if (auto* e = std::get_if<golang::FieldError>(&checked)) {
        RunResult res;
        res.error = e->message;
        return res;
    }
    const golang::ModulesJob mj = std::get<golang::ModulesJob>(checked);
    LockfileFetch f;
    f.inputs = golang::ModulesInputs(mj);
    // The proxy's URL, from the client's GOPROXY, never this machine's
    // (GO-003 rule 2).
    f.influences = golang::ModulesInfluences(mj);
    f.dir = "modcache";
    const std::string goMod = f.inputs[0], goSum = f.inputs[1];
    f.fetch = [&, mj, goMod, goSum](const std::string& modcache, const std::string& tmp, const download::Options& o) -> std::optional<std::string> {
        const auto proxied = golang::ProxyURL(mj.goproxy);
        if (auto* e = std::get_if<1>(&proxied)) return *e;
        const std::string& proxy = std::get<0>(proxied);
        debug(std::format("proxy: {}", proxy));
        auto modText = readWhole(slash(root, goMod));
        if (!modText) return std::format("{} can't be read", goMod);
        auto sumText = readWhole(slash(root, goSum));
        if (!sumText) return std::format("{} can't be read", goSum);
        auto mod = golang::ParseGoMod(*modText);
        if (auto* e = std::get_if<golang::ParseError>(&mod)) return std::format("{}:{}: {}", goMod, e->line, e->message);
        auto sum = golang::ParseGoSum(*sumText);
        if (auto* e = std::get_if<golang::ParseError>(&sum)) return std::format("{}:{}: {}", goSum, e->line, e->message);
        // A vendor directory isn't supported (GO-003).
        const std::string vendor = mj.module.empty() ? std::string("vendor") : mj.module + "/vendor";
        if (isDirectory(slash(root, vendor))) return std::format("{}: the module has the vendor directory {}, which Jolt doesn't support", goMod, vendor);
        auto plan = golang::Plan(std::get<golang::GoMod>(mod), std::get<std::vector<golang::SumLine>>(sum), goMod, goSum);
        if (auto* e = std::get_if<std::string>(&plan)) return *e;
        return golang::FetchAll(std::get<std::vector<golang::Fetch>>(plan), proxy, modcache, tmp, o);
    };
    return runLockfileFetch(req, root, f);
}

RunResult Executor::runNpmPackages(const RunRequest& req, const std::string& root) {
    const dsl::DeclaredJob& job = *req.job;
    RunResult res;
    std::string dir;
    if (auto it = job.fields.find("dir"); it != job.fields.end()) dir = it->second.text;
    if (dir == ".") dir.clear();
    const std::string lock = dir.empty() ? std::string("package-lock.json") : dir + "/package-lock.json";
    // Only package-lock.json (NODE-001 rule 5).
    if (!isRegular(slash(root, lock))) {
        for (const char* other : {"yarn.lock", "pnpm-lock.yaml"}) {
            const std::string o = dir.empty() ? std::string(other) : dir + "/" + other;
            if (isRegular(slash(root, o))) {
                res.error = std::format("{}: {} has {} and no package-lock.json: only package-lock.json is supported; run npm install to write one", req.name,
                                        dir.empty() ? std::string(".") : dir, other);
                return res;
            }
        }
    }
    // The registry, from the client's npm_config_registry (rule 4): any
    // other value than an https URL fails the job before anything is
    // fetched.
    std::string value;
    if (auto it = job.fields.find(node::RegistryField); it != job.fields.end()) value = it->second.Plain();
    auto registry = node::RegistryURL(value);
    if (auto* e = std::get_if<1>(&registry)) {
        res.error = std::format("{}: {}", req.name, *e);
        return res;
    }
    const std::string url = std::get<0>(registry);
    // The platform npm ci installs for, the configuration's execution
    // platform: optional packages for others aren't fetched (rule 3).
    std::string os, cpu;
    if (req.config) {
        auto attr = [&](const char* name) {
            auto it = req.config->attrs.find(name);
            return it == req.config->attrs.end() ? std::string() : it->second.Plain();
        };
        os = node::NpmOs(req.config->exec_os.empty() ? attr("os") : req.config->exec_os);
        cpu = node::NpmCpu(req.config->exec_arch.empty() ? attr("arch") : req.config->exec_arch);
    }
    LockfileFetch f;
    f.inputs = {lock};
    // The registry's URL and the platform count, not the tarballs, which
    // their integrity hashes pin (rule 9).
    f.influences = {{"registry", url}, {"platform", os + "/" + cpu}};
    f.dir = node::CacheDir;
    f.fetch = [&, lock, url, os, cpu](const std::string& out, const std::string& tmp, const download::Options& o) -> std::optional<std::string> {
        debug(std::format("registry: {}, platform: {}/{}", url, os, cpu));
        auto text = readWhole(slash(root, lock));
        if (!text) return std::format("{} can't be read", lock);
        auto parsed = node::ParseLock(*text);
        if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: {}", lock, *e);
        auto plan = node::Plan(std::get<node::Lock>(parsed), url, os, cpu);
        if (auto* e = std::get_if<std::string>(&plan)) return std::format("{}: {}", lock, *e);
        return node::FetchTarballs(std::get<std::vector<node::Tarball>>(plan), out, tmp, o);
    };
    return runLockfileFetch(req, root, f);
}

RunResult Executor::runRustCrates(const RunRequest& req, const std::string& root) {
    const dsl::DeclaredJob& job = *req.job;
    auto checked = rust::CheckCrates(job.fields, req.task);
    if (auto* e = std::get_if<rust::FieldError>(&checked)) {
        RunResult res;
        res.error = e->message;
        return res;
    }
    LockfileFetch f;
    const std::string lock = rust::CratesInput(std::get<rust::CratesJob>(checked));
    f.inputs = {lock};
    f.influences = {{"registry", rust::CratesURL}};
    f.dir = "crates";
    f.fetch = [&, lock](const std::string& dir, const std::string& tmp, const download::Options& o) -> std::optional<std::string> {
        auto text = readWhole(slash(root, lock));
        if (!text) return std::format("{} can't be read", lock);
        auto locked = rust::ParseCargoLock(*text);
        if (auto* e = std::get_if<rust::TomlError>(&locked)) return std::format("{}:{}: {}", lock, e->line, e->message);
        auto plan = rust::Plan(std::get<std::vector<rust::LockedPackage>>(locked), lock);
        if (auto* e = std::get_if<std::string>(&plan)) return *e;
        return rust::FetchCrates(std::get<std::vector<rust::Crate>>(plan), dir, tmp, o);
    };
    return runLockfileFetch(req, root, f);
}

RunResult Executor::runOciBuild(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    const std::string platform = req.config ? req.config->attrs.at("os").Plain() + "/" + req.config->attrs.at("arch").Plain() : std::string();
    auto checked = oci::CheckBuild(job.fields, req.task, req.task_dir, platform, false, {});
    if (auto* e = std::get_if<oci::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const oci::BuildJob& bj = std::get<oci::BuildJob>(checked);
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    if (!bj.index.empty()) return runOciIndex(req, bj);  // DOCKER-006
    std::string text = bj.source;
    if (!bj.text) {
        auto t = readWhole(slash(root, bj.source));
        if (!t) return failNow(std::format("the Dockerfile {} can't be read", bj.source));
        text = *t;
    }
    std::set<std::string> images;
    for (const auto& [name, v] : bj.froms) images.insert(name);
    auto planned = oci::PlanBuild(text, bj, images);
    auto where = [&](const oci::DockerfileError& e) {
        return e.line > 0 ? std::format("{}:{}: {}", bj.text ? std::string("the Dockerfile") : bj.source, e.line, e.message) : e.message;
    };
    if (auto* e = std::get_if<oci::DockerfileError>(&planned)) return failNow(where(*e));
    const oci::Plan& plan = std::get<oci::Plan>(planned);
    // The files and symbolic links below the context, without the output
    // directory .jolt; a link is listed by its own path, never followed
    // (CACHE-004, IDENT-001).
    std::string contextDir = bj.context.empty() ? root : slash(root, bj.context);
    std::vector<std::string> listing;
    // A context in a job's output is read once the job is staged
    // (DOCKER-001 rule 1).
    const bool producedContext = !bj.context_output.producer.empty();
    if (!producedContext) {
        filepath::WalkDir(contextDir, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            const std::string p(at);
            if (p == contextDir) return nullptr;
            if (d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
            const os::FileMode t = d->Type();
            if (t.IsRegular() || (t & os::ModeSymlink)) listing.push_back(relativeTo(p, contextDir));
            return nullptr;
        });
        std::sort(listing.begin(), listing.end());
    }
    // .dockerignore excludes files of the context, and is an input itself
    // (DOCKER-005).
    const auto ignoreFile = oci::IgnoreFile(bj, [&](const std::string& p) { return isRegular(slash(root, p)); });
    std::string ignoreText;
    if (ignoreFile) {
        ignoreText = readWhole(slash(root, *ignoreFile)).value_or("");
        listing = oci::Unignored(listing, ignoreText);
    }
    auto files = producedContext ? std::variant<std::vector<std::string>, oci::DockerfileError>(std::vector<std::string>{}) : oci::ContextFiles(plan, listing, bj.stage);
    if (auto* e = std::get_if<oci::DockerfileError>(&files)) return failNow(where(*e));
    // The images and stages its stage reads; every image without a stage.
    std::vector<std::string> usedImages = plan.images;
    std::vector<std::size_t> usedStages;
    if (bj.stage) {
        auto im = plan.stage_images.find(*bj.stage);
        usedImages = im == plan.stage_images.end() ? std::vector<std::string>{} : im->second;
        if (auto d = plan.stage_deps.find(*bj.stage); d != plan.stage_deps.end()) usedStages = d->second;
    }

    // ---- the fingerprint: the Dockerfile, the path, content and mode of
    // each file its COPY and ADD read, the params and the base images, by
    // the fingerprints of the jobs that made them (DOCKER-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    std::vector<std::string> inputs;
    if (bj.text) text1({"source", bj.source});
    else inputs.push_back(bj.source);
    for (const auto& f : std::get<std::vector<std::string>>(files)) inputs.push_back(bj.context.empty() ? f : bj.context + "/" + f);
    if (ignoreFile && std::find(inputs.begin(), inputs.end(), *ignoreFile) == inputs.end()) inputs.push_back(*ignoreFile);
    for (const auto& in : inputs) {
        auto id = ident::IdentifyFile(root, in, &index_);
        if (auto* e = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *e));
        inf.inputs.push_back(std::get<ident::FileId>(id));
    }
    text1({"context", bj.context});
    // A context in a job's output: that job's fingerprint and the path
    // within its output (DOCKER-001 rule 9).
    if (producedContext) {
        auto it = req.producers.find(bj.context_output.producer);
        if (it == req.producers.end()) return failNow(std::format("the context {} isn't another job's output", bj.context_output.text));
        text1({"context-output", bj.context_output.text});
        inf.generated.push_back(ident::GeneratedInput{it->second, bj.context_output.text});
    }
    for (const auto& [k, v] : bj.buildargs) text1({"buildarg", k, v});
    for (const auto& [k, v] : bj.labels) text1({"label", k, v});
    for (const auto& [k, v] : bj.annotations) text1({"annotation", k, v});
    text1({"target", bj.target});
    text1({"platform", bj.platform});
    for (const auto& t : bj.tags) text1({"tag", t});
    text1({"compression", bj.compression});
    text1({"extract", bj.extract ? "true" : "false"});
    text1({"squash", bj.squash ? "true" : "false"});
    text1({"build-platform", bj.build_platform});  // DOCKER-006
    if (bj.index_member) text1({"index-member"});
    if (bj.stage) text1({"stage-platform", plan.stages.at(*bj.stage).platform});
    for (const auto& [name, triggers] : bj.onbuild) {
        std::vector<std::string> parts{"onbuild", name};
        parts.insert(parts.end(), triggers.begin(), triggers.end());
        text1(std::move(parts));
    }
    if (bj.stage) text1({"stage", oci::StageLabel(plan, *bj.stage)});
    std::map<std::string, std::string> bases;
    std::map<std::size_t, std::string> stages;
    for (std::size_t d : usedStages) {
        auto it = bj.stage_inputs.find(d);
        if (it == bj.stage_inputs.end() || it->second.producer.empty() || !req.producers.contains(it->second.producer)) {
            return failNow(std::format("the result of the stage {} isn't another job's output", oci::StageLabel(plan, d)));
        }
        text1({"stage-input", oci::StageLabel(plan, d)});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(it->second.producer), it->second.text});
    }
    for (const auto& name : usedImages) {
        const dsl::Value& a = bj.froms.at(name);
        if (a.producer.empty() || !req.producers.contains(a.producer)) return failNow(std::format("the image \"{}\" isn't another job's archive", name));
        text1({"from", name});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(a.producer), a.text});
    }
    // The layers of its RUN steps, which their oci.run jobs made (DOCKER-004).
    for (const auto& [idx, a] : bj.run_layers) {
        if (a.producer.empty() || !req.producers.contains(a.producer)) return failNow(std::format("the layer of the RUN step {} isn't another job's output", idx));
        text1({"run-layer", std::to_string(idx)});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(a.producer), a.text});
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- the assembly, outside any sandbox and without a command.
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    std::size_t k = 0;
    for (const auto& name : usedImages) {
        const dsl::Value& a = bj.froms.at(name);
        std::string file = slash(slash(stage, "tmp"), std::format("base-{}.oci.tar", k++));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        bases[name] = file;
    }
    for (std::size_t d : usedStages) {
        const dsl::Value& a = bj.stage_inputs.at(d);
        std::string file = slash(slash(stage, "tmp"), std::format("stage-{}.oci.tar", d));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        stages[d] = file;
    }
    std::map<std::size_t, std::string> runs;
    for (const auto& [idx, a] : bj.run_layers) {
        std::string file = slash(slash(stage, "tmp"), std::format("run-{}.layer.tar", idx));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        runs[idx] = file;
    }
    if (producedContext) {
        if (auto e = stageOciContext(req, bj, stage, ignoreFile.has_value(), contextDir, listing, ignoreText)) return failed(*e);
        auto checkedFiles = oci::ContextFiles(plan, listing, bj.stage);
        if (auto* e = std::get_if<oci::DockerfileError>(&checkedFiles)) return failed(where(*e));
    }
    oci::BuildInput input{contextDir, bases, stages, slash(stage, "tmp"), slash(stage, "out"), job.outputs, runs, {}, {}, {}};
    input.ignore = ignoreText;
    ociFetchers(input);
    auto built = oci::Build(bj, plan, input);
    if (auto* e = std::get_if<oci::DockerfileError>(&built)) return failed(where(*e));
    if (auto e = cache_.Store(fp, slash(stage, "out"), std::get<std::vector<std::string>>(built), "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runOciIndex(const RunRequest& req, const oci::BuildJob& bj) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    // ---- the fingerprint: each platform's image by the fingerprint of
    // the job that built it, in the order of platforms, and the tags,
    // annotations and compression (DOCKER-006).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    text1({"index"});
    for (const auto& [platform, a] : bj.index) {
        if (a.producer.empty() || !req.producers.contains(a.producer)) return failNow(std::format("the image for {} isn't another job's output", platform));
        text1({"image", platform});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(a.producer), a.text});
    }
    for (const auto& t : bj.tags) text1({"tag", t});
    for (const auto& [k, v] : bj.annotations) text1({"annotation", k, v});
    text1({"compression", bj.compression});
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    std::map<std::string, std::string> archives;
    std::size_t k = 0;
    for (const auto& [platform, a] : bj.index) {
        std::string file = slash(slash(stage, "tmp"), std::format("image-{}.oci.tar", k++));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        archives[platform] = file;
    }
    auto built = oci::BuildIndex(bj, archives, slash(stage, "tmp"), slash(stage, "out"), job.outputs);
    if (auto* e = std::get_if<oci::DockerfileError>(&built)) return failed(e->message);
    if (auto e = cache_.Store(fp, slash(stage, "out"), std::get<std::vector<std::string>>(built), "")) return failed(*e);
    print_(report("succeeded", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

void Executor::ociFetchers(oci::BuildInput& in) const {
    in.fetch = [this](const std::string& url, const std::string& sha256, const std::string& file) -> std::optional<std::string> {
        download::Job dj;
        dj.method = "GET";
        dj.url = url;
        dj.redirect = "follow";
        dj.sha256 = sha256;
        dj.extract = false;
        dj.filename = filepath::Base(file).str();
        return download::Fetch(dj, file, http_);
    };
    in.checkout = [this](const std::string& url, const std::string& commit, bool keepGitDir, const std::string& dir) -> std::optional<std::string> {
        git::Job gj;
        gj.url = url;
        gj.rev = commit;
        gj.keep_git = keepGitDir;
        git::Programs progs;
        auto exe = findProgram("git");
        if (!exe) return std::format("the host program \"git\" isn't on the PATH of {}", machineName());
        progs.git = absoluteNormal(*exe);
        if (nix_ && nixVariables_) {
            progs.path = nix_->Variable("PATH").value_or("");
        } else if (auto [p, set] = os::LookupEnv("PATH"); set) {
            progs.path = p.str();
        }
        const std::string tmp = dir + ".tmp";
        if (auto err = os::MkdirAll(tmp, 0777)) return std::format("can't create {}: {}", tmp, errText(err));
        return git::Checkout(gj, progs, tmp, dir, git_);
    };
}

RunResult Executor::runOciRun(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    const std::string platform = req.config ? req.config->attrs.at("os").Plain() + "/" + req.config->attrs.at("arch").Plain() : std::string();
    auto checked = oci::CheckBuild(job.fields, req.task, req.task_dir, platform, false, {});
    if (auto* e = std::get_if<oci::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const oci::BuildJob& bj = std::get<oci::BuildJob>(checked);
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    if (!bj.stage || !bj.run) return failNow("the job names no RUN step");
    std::string text = bj.source;
    if (!bj.text) {
        auto t = readWhole(slash(root, bj.source));
        if (!t) return failNow(std::format("the Dockerfile {} can't be read", bj.source));
        text = *t;
    }
    std::set<std::string> images;
    for (const auto& [name, v] : bj.froms) images.insert(name);
    auto planned = oci::PlanBuild(text, bj, images);
    const std::string dockerfile = bj.text ? std::string("the Dockerfile") : bj.source;
    auto where = [&](const oci::DockerfileError& e) { return e.line > 0 ? std::format("{}:{}: {}", dockerfile, e.line, e.message) : e.message; };
    if (auto* e = std::get_if<oci::DockerfileError>(&planned)) return failNow(where(*e));
    const oci::Plan& plan = std::get<oci::Plan>(planned);
    const oci::Plan::Run* step = oci::RunAt(plan, *bj.stage, *bj.run);
    if (!step) return failNow(std::format("the stage {} has no RUN at instruction {}", oci::StageLabel(plan, *bj.stage), *bj.run));
    const oci::Stage& stageDef = plan.stages.at(*bj.stage);
    std::string contextDir = bj.context.empty() ? root : slash(root, bj.context);
    std::vector<std::string> listing;
    // A context in a job's output is read once the job is staged
    // (DOCKER-001 rule 1).
    const bool producedContext = !bj.context_output.producer.empty();
    if (!producedContext) {
        filepath::WalkDir(contextDir, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            const std::string p(at);
            if (p == contextDir) return nullptr;
            if (d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
            const os::FileMode t = d->Type();
            if (t.IsRegular() || (t & os::ModeSymlink)) listing.push_back(relativeTo(p, contextDir));
            return nullptr;
        });
        std::sort(listing.begin(), listing.end());
    }
    const auto ignoreFile = oci::IgnoreFile(bj, [&](const std::string& p) { return isRegular(slash(root, p)); });
    std::string ignoreText;
    if (ignoreFile) {
        ignoreText = readWhole(slash(root, *ignoreFile)).value_or("");
        listing = oci::Unignored(listing, ignoreText);
    }
    auto files = producedContext ? std::variant<std::vector<std::string>, oci::DockerfileError>(std::vector<std::string>{}) : oci::ContextFiles(plan, listing, bj.stage, bj.run);
    if (auto* e = std::get_if<oci::DockerfileError>(&files)) return failNow(where(*e));

    // ---- the fingerprint (DOCKER-004 rule 8): the platform, the global
    // ARGs, the stage's FROM and its instructions up to and including the
    // step, the build args in effect, the files its COPY and ADD
    // instructions and its bind mounts read, the base image, the stages it
    // reads and the layers of the earlier steps by the fingerprints of the
    // jobs that made them, and the names of its capabilities; not the rest
    // of the Dockerfile.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    text1({"platform", bj.platform});
    text1({"build-platform", bj.build_platform});  // DOCKER-006
    text1({"stage-platform", plan.stages.at(*bj.stage).platform});
    for (const auto& a : plan.global_args) text1({"global", a.keyword, a.args});
    text1({"stage", oci::StageLabel(plan, *bj.stage)});
    text1({"from", stageDef.from});
    for (std::size_t k = 0; k <= *bj.run && k < stageDef.instructions.size(); ++k) {
        std::vector<std::string> parts{"instruction"};
        for (auto& p : oci::InstructionText(stageDef.instructions[k])) parts.push_back(std::move(p));
        text1(std::move(parts));
    }
    for (const auto& [k, v] : oci::StepArgs(bj, plan, *bj.stage, *bj.run)) text1({"buildarg", k, v});
    text1({"context", bj.context});
    {
        std::vector<std::string> inputs;
        for (const auto& f : std::get<std::vector<std::string>>(files)) inputs.push_back(bj.context.empty() ? f : bj.context + "/" + f);
        if (ignoreFile && std::find(inputs.begin(), inputs.end(), *ignoreFile) == inputs.end()) inputs.push_back(*ignoreFile);
        for (const auto& in : inputs) {
            auto id = ident::IdentifyFile(root, in, &index_);
            if (auto* e = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *e));
            inf.inputs.push_back(std::get<ident::FileId>(id));
        }
    }
    // A context in a job's output (DOCKER-001 rule 9).
    if (producedContext) {
        auto it = req.producers.find(bj.context_output.producer);
        if (it == req.producers.end()) return failNow(std::format("the context {} isn't another job's output", bj.context_output.text));
        text1({"context-output", bj.context_output.text});
        inf.generated.push_back(ident::GeneratedInput{it->second, bj.context_output.text});
    }
    for (std::size_t d : step->stages) {
        auto it = bj.stage_inputs.find(d);
        if (it == bj.stage_inputs.end() || it->second.producer.empty() || !req.producers.contains(it->second.producer)) {
            return failNow(std::format("the result of the stage {} isn't another job's output", oci::StageLabel(plan, d)));
        }
        text1({"stage-input", oci::StageLabel(plan, d)});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(it->second.producer), it->second.text});
    }
    for (const auto& name : step->images) {
        const dsl::Value& a = bj.froms.at(name);
        if (a.producer.empty() || !req.producers.contains(a.producer)) return failNow(std::format("the image \"{}\" isn't another job's archive", name));
        text1({"image", name});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(a.producer), a.text});
    }
    for (const auto& [idx, a] : bj.run_layers) {
        if (idx >= *bj.run) continue;
        if (a.producer.empty() || !req.producers.contains(a.producer)) return failNow(std::format("the layer of the RUN step {} isn't another job's output", idx));
        text1({"run-layer", std::to_string(idx)});
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(a.producer), a.text});
    }
    for (const auto& c : job.caps) text1({"cap", c});
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- what the machine needs (DOCKER-004 rules 4 and 11).
    Machine fallback;
    if (!machine_) fallback.name = machineName();
    const Machine& machine = machine_ ? *machine_ : fallback;
    const unsigned uid = static_cast<unsigned>(os::Getuid());
    const std::string user = oci::UserName(uid);
    oci::RunSupport support = oci::CheckRunSupport(machine.path ? *machine.path : os::Getenv("PATH").str(), machine.subuid_file, machine.subgid_file, user, uid);
    if (support.missing) return failNow(std::format("RUN needs a subordinate uid range: {}", *support.missing));
    const std::string& stepPlatform = stageDef.platform;
    if (!oci::RunsPlatform(stepPlatform, machine.binfmt_dir)) {
        return failNow(std::format("the step is for the platform {}, which isn't this machine's, and no emulator is registered for it with binfmt_misc "
                                   "(with the F flag)",
                                   stepPlatform));
    }

    // The CPUs it runs on, machine-wide (ENGINE-005).
    CpuGrant grant = AcquireCpus(cpus_, build_cpus_.get(), job.resources.cpus, std::chrono::seconds(60), jobserver_.get(), req.abandon);
    CpusToCaller toCaller{req, grant};  // ENGINE-003 rule 8
    CpusCounted counted = countCpus(req, grant);  // DIST-001 rule 26
    // Cancelled while it waited for them (ENGINE-003): never staged.
    if (req.abandon && req.abandon()) {
        res.cancelled = true;
        return res;
    }
    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp", "scratch", "step"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Its line, and then its output, each part on its stream (ENGINE-006
    // rules 7 and 28).
    auto jobLine = [&](const char* state, const std::vector<sandbox::OutputPart>& output) {
        const std::string took = seconds(std::chrono::steady_clock::now() - start);
        if (!job_lines_) return print_(report(state, req.name, took, sandbox::JoinOutput(output)));
        const std::string line = report(state, req.name, took, "");
        job_lines_(line, line, output, std::string_view(state) == "succeeded");
    };
    auto failed = [&](const std::string& why, const std::vector<sandbox::OutputPart>& output = {}) {
        res.error = std::format("{}: {}", req.name, why);
        jobLine("failed", output);
        return res;
    };
    debug(std::format("run {}", req.name));
    std::map<std::string, std::string> bases;
    std::map<std::size_t, std::string> stageFiles;
    std::map<std::size_t, std::string> runs;
    std::size_t n = 0;
    for (const auto& name : step->images) {
        const dsl::Value& a = bj.froms.at(name);
        std::string file = slash(slash(stage, "tmp"), std::format("base-{}.oci.tar", n++));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        bases[name] = file;
    }
    for (std::size_t d : step->stages) {
        const dsl::Value& a = bj.stage_inputs.at(d);
        std::string file = slash(slash(stage, "tmp"), std::format("stage-{}.oci.tar", d));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        stageFiles[d] = file;
    }
    for (const auto& [idx, a] : bj.run_layers) {
        if (idx >= *bj.run) continue;
        std::string file = slash(slash(stage, "tmp"), std::format("run-{}.layer.tar", idx));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, file)) return failed(*e);
        runs[idx] = file;
    }
    if (producedContext) {
        if (auto e = stageOciContext(req, bj, stage, ignoreFile.has_value(), contextDir, listing, ignoreText)) return failed(*e);
        auto checkedFiles = oci::ContextFiles(plan, listing, bj.stage, bj.run);
        if (auto* e = std::get_if<oci::DockerfileError>(&checkedFiles)) return failed(where(*e));
    }
    oci::BuildInput input{contextDir, bases, stageFiles, slash(stage, "tmp"), slash(stage, "out"), {}, runs, {}, {}, {}};
    input.ignore = ignoreText;
    ociFetchers(input);
    auto prepared = oci::PrepareStep(bj, plan, input);
    if (auto* e = std::get_if<oci::DockerfileError>(&prepared)) return failed(where(*e));
    const oci::StepState& st = std::get<oci::StepState>(prepared);

    sandbox::Spec spec;
    spec.cancel = req.cancel;
    spec.scratch = slash(stage, "scratch");
    spec.cwd = st.workdir;
    spec.cpus = grant.Cpus();
    spec.timeout = std::chrono::seconds(job.resources.timeout);
    // The network caps.network gives, unless the step says none (rule 6).
    spec.network = std::find(job.caps.begin(), job.caps.end(), "network") != job.caps.end() && st.step.network != "none";
    // Checked for violations in a build that audits, and never with
    // caps.sandbox (SANDBOX-011, SANDBOX-009).
    spec.detect = req.audit.value_or(audit_) && std::find(job.caps.begin(), job.caps.end(), "sandbox") == job.caps.end();
    if (st.step.exec) {
        spec.argv = st.step.argv;
    } else {
        spec.argv = st.shell;
        spec.argv.push_back(st.step.script);
    }
    // Its environment: the image's ENV and the ARGs in effect, a PATH if
    // the image has none, and SOURCE_DATE_EPOCH (rule 5); HOME the sandbox
    // gives from the image's /etc/passwd.
    spec.env = st.env;
    auto hasEnv = [&](const std::string& k) { return std::any_of(spec.env.begin(), spec.env.end(), [&](const auto& kv) { return kv.first == k; }); };
    if (!hasEnv("PATH")) spec.env.emplace_back("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
    std::erase_if(spec.env, [](const auto& kv) { return kv.first == "SOURCE_DATE_EPOCH"; });
    spec.env.emplace_back("SOURCE_DATE_EPOCH", "0");
    sandbox::ImageStep& s = spec.step.emplace();
    s.layers = st.layers;
    s.dir = slash(stage, "step");
    s.layer = slash(slash(stage, "out"), oci::RunOutput(plan, *step));
    s.user = st.user;
    s.subuid = support.subuid;
    s.subgid = support.subgid;
    s.newuidmap = support.newuidmap;
    s.newgidmap = support.newgidmap;
    // Its mounts (rule 7); cache mounts whose sharing isn't shared one job
    // at a time; secrets' values never in its output.
    std::vector<std::string> secretValues;
    std::vector<DeviceLock> held;
    std::size_t k = 0;
    for (const auto& m : st.step.mounts) {
        sandbox::StepMount sm;
        sm.kind = m.type;
        sm.target = m.target;
        sm.rw = m.rw;
        sm.size = m.size;
        if (m.type == "bind") {
            if (m.from.empty()) {
                std::string src = normal(slash(contextDir, m.source));
                if (src != normal(contextDir) && !src.starts_with(normal(contextDir) + "/")) {
                    return failed(where(oci::DockerfileError{step->line, std::format("RUN --mount source={} leaves the context", m.source)}));
                }
                sm.source = src;
            } else {
                sm.layers = st.mounted.at(m.from);
                sm.source = m.source;
            }
        } else if (m.type == "secret") {
            SecretValue v = LookUpSecret(machine, m.id);
            if (!v.value) {
                if (!m.required) continue;
                return failed(std::format("caps.secret.{}: {}", m.id, v.error));
            }
            secretValues.push_back(*v.value);
            if (!m.env.empty()) spec.env.emplace_back(m.env, *v.value);
            if (m.target.empty()) continue;
            sm.source = slash(spec.scratch, std::format("secret-{}", k++));
            os::MkdirAll(spec.scratch, 0700);
            if (auto err = os::WriteFile(sm.source, std::string_view(*v.value), 0600)) return failed(std::format("can't write the secret {}: {}", m.id, err.Error().str()));
            sm.uid = m.uid.value_or(0);
            sm.gid = m.gid.value_or(0);
            sm.mode = m.mode.value_or(0400);
        } else if (m.type == "cache") {
            // Per task, id and platform, below the local cache directory.
            ident::Hasher h;
            ident::Encoder e(h);
            e.String(req.FingerprintTask());
            e.String(m.id);
            e.String(bj.platform);
            const std::string dir = slash(slash(cache_.Dir(), "oci-cache"), ident::Hex(h.Final()).substr(0, 32));
            os::MkdirAll(dir, 0700);
            if (m.sharing != "shared") {
                auto lock = DeviceLock::Acquire(slash(cache_.Dir(), "oci-cache"), dir, [&] { return req.cancel && req.cancel->Stopped(); });
                if (auto* le = std::get_if<std::string>(&lock)) return failed(*le);
                held.push_back(std::move(std::get<DeviceLock>(lock)));
            }
            sm.source = dir;
            sm.uid = m.uid.value_or(0);
            sm.gid = m.gid.value_or(0);
            sm.mode = m.mode.value_or(-1);
        }
        s.mounts.push_back(std::move(sm));
    }
    if (debug_) {
        std::string cmd, env;
        for (const auto& a : spec.argv) cmd += (cmd.empty() ? "" : " ") + a;
        for (const auto& [kk, v] : spec.env) env += std::format("\n  {}={}", kk, v);
        debug(Redact(std::format("run {}\ncommand: {}\nworking directory: {}\nuser: {}\nenvironment:{}", req.name, cmd, spec.cwd,
                                 st.user.empty() ? std::string("root") : st.user, env),
                     secretValues));
    }
    // Its secrets masked as it writes (SANDBOX-007), and its output handed
    // over as the filter emits it (ENGINE-006 rule 29).
    OutputFilter filter(secretValues, false, [&](std::string_view text, bool to_stderr) {
        if (req.output) req.output(text, to_stderr);
    });
    spec.on_output = [&](std::string_view data, bool to_stderr) { filter.Write(data, to_stderr); };
    // Only the command counts as running, not the setup before it (ENGINE-006 rule 30).
    if (req.command_started) req.command_started();
    sandbox::Result r = sandbox::Run(spec);
    filter.Close();
    if (req.command_ended) req.command_ended();
    r.parts = filter.Emitted();
    r.output = sandbox::JoinOutput(r.parts);
    if (req.log_file) {
        os::MkdirAll(parentPath(*req.log_file), 0777);
        writeText(*req.log_file, r.output);
    }
    const std::string at = std::format("{}:{}", dockerfile, step->line);
    // Cancelled while it ran, by a second interrupt (ENGINE-003): it
    // publishes nothing (CACHE-INV-002).
    if (r.cancelled) {
        res.cancelled = true;
        res.error = std::format("{}: RUN: {}", at, r.error.value_or("cancelled"));
        print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    }
    // What it tried that the sandbox forbids, and its exit status too
    // (rule 10).
    if (!r.violations.empty()) {
        const std::string status = !r.error && r.exit_code != 0 ? std::format(" exited with code {};", r.exit_code) : std::string(":");
        return failed(std::format("{}: RUN{} {}", at, status, sandbox::ViolationsText(r.violations)), r.parts);
    }
    if (r.timed_out) return failed(std::format("{}: RUN timed out after {}", at, TimeLimitText(job.resources.timeout)), r.parts);
    if (r.error) return failed(std::format("{}: RUN: {}", at, *r.error), r.parts);
    if (r.exit_code != 0) return failed(std::format("{}: RUN exited with code {}", at, r.exit_code), r.parts);
    if (auto e = cache_.Store(fp, slash(stage, "out"), {oci::RunOutput(plan, *step)}, r.output)) return failed(*e, r.parts);
    jobLine("succeeded", r.parts);
    return res;
}

RunResult Executor::runOciPush(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = oci::CheckPush(job.fields, req.task);
    if (auto* e = std::get_if<oci::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const oci::PushJob& pj = std::get<oci::PushJob>(checked);
    if (pj.archive.producer.empty() || !req.producers.contains(pj.archive.producer)) {
        res.error = std::format("{}: {} isn't the archive of an image another job built", req.name, pj.archive.text);
        return res;
    }

    // ---- its fingerprint only describes it: it is never looked up and
    // publishes nothing, and runs in every build that needs it (DOCKER-003).
    // No credential is part of it.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.task = req.FingerprintTask();
    inf.generated.push_back(ident::GeneratedInput{req.producers.at(pj.archive.producer), pj.archive.text});
    for (const auto& r : pj.refs) inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, r.String(), {}}});
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe || req.inspect || req.lookup_only) return res;

    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", ident::Hex(res.fingerprint).substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    std::string archive = slash(slash(stage, "tmp"), fileName(pj.archive.text));
    if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(pj.archive.producer)), pj.archive.text, archive)) return failed(*e);
    std::variant<std::vector<oci::Pushed>, std::string> pushed;
    {
        TransferScope transfer(transfers_, req.name, true);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        pushed = oci::Push(archive, pj.refs, slash(stage, "tmp"), o);
    }
    if (auto* e = std::get_if<std::string>(&pushed)) return failed(*e);
    // Its line names each reference and the image's digest (DOCKER-003).
    std::string line = req.name;
    for (const auto& p : std::get<std::vector<oci::Pushed>>(pushed)) {
        line += std::format(" {}@{}", p.ref, p.digest);
        debug(std::format("pushed {}: {} blob(s) uploaded", p.ref, p.uploaded));
    }
    print_(report("succeeded", line, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runHttpPut(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = publish::Check(job.fields, req.task);
    if (auto* e = std::get_if<publish::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const publish::PutJob& pj = std::get<publish::PutJob>(checked);
    const dsl::Value& file = pj.file;
    if (!file.producer.empty() && !req.producers.contains(file.producer)) {
        res.error = std::format("{}: {} isn't the output of another job", req.name, file.text);
        return res;
    }

    // ---- its fingerprint only identifies it: its kind, params, never the
    // secret's value, and its file, by the fingerprint of the job that
    // produces it or, a workspace file, by its content (PUBLISH-001 rule
    // 10, IDENT-INV-001). It is never looked up and publishes nothing.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.task = req.FingerprintTask();
    if (!file.producer.empty()) {
        inf.generated.push_back(ident::GeneratedInput{req.producers.at(file.producer), file.text});
    } else {
        auto id = ident::IdentifyFile(root, file.text, &index_);
        if (auto* e = std::get_if<std::string>(&id)) {
            res.error = std::format("{}: the file {}", req.name, *e);
            return res;
        }
        inf.inputs.push_back(std::get<ident::FileId>(id));
    }
    for (const auto& field : publish::Influences(pj)) {
        ident::Arg arg;
        for (const auto& part : field) arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    inf.caps = job.caps;  // the secret's name only (SANDBOX-007)
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe || req.inspect || req.lookup_only) return res;

    // The secret, from the machine that runs the job (PUBLISH-001 rule 8,
    // SANDBOX-007 rule 2).
    std::string authorization;
    std::vector<std::string> secretValues;
    if (!pj.secret.empty()) {
        Machine fallback;
        if (!machine_) fallback.name = machineName();
        const Machine& machine = machine_ ? *machine_ : fallback;
        SecretValue v = LookUpSecret(machine, pj.secret);
        if (!v.value) {
            res.error = std::format("{}: caps.secret.{}: {}", req.name, pj.secret, v.error);
            return res;
        }
        secretValues.push_back(*v.value);
        authorization = publish::Authorization(pj.auth, pj.username, *v.value);
    }

    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", ident::Hex(res.fingerprint).substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = Redact(std::format("{}: {}", req.name, why), secretValues);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}\nrequest: PUT {}", req.name, pj.target));
    std::string path;
    if (!file.producer.empty()) {
        path = slash(slash(stage, "tmp"), publish::FileName(file.text));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(file.producer)), file.text, path, cache::LocalCache::Place::link)) return failed(*e);
    } else {
        path = slash(root, file.text);
    }
    std::variant<publish::Uploaded, std::string> put;
    {
        TransferScope transfer(transfers_, req.name, true);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        put = publish::Put(pj, path, authorization, secretValues, o);
    }
    if (auto* e = std::get_if<std::string>(&put)) return failed(*e);
    // Its line names the URL and the status code (PUBLISH-001 rule 4).
    res.detail = std::format("{} {}", pj.target, std::get<publish::Uploaded>(put).status);
    if (print_published_) print_(report("succeeded", req.name + " " + res.detail, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

RunResult Executor::runGithubRelease(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = publish::CheckRelease(job.fields, req.task);
    if (auto* e = std::get_if<publish::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const publish::ReleaseJob& rj = std::get<publish::ReleaseJob>(checked);
    for (const auto& a : rj.assets) {
        if (!a.producer.empty() && !req.producers.contains(a.producer)) {
            res.error = std::format("{}: {} isn't the output of another job", req.name, a.text);
            return res;
        }
    }

    // ---- its fingerprint only identifies it: its kind, params, never the
    // secret's value, and its assets, by the fingerprints of the jobs that
    // produce them or, workspace files, by their content (PUBLISH-001 rule
    // 10, IDENT-INV-001). It is never looked up and publishes nothing.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.task = req.FingerprintTask();
    for (const auto& a : rj.assets) {
        if (!a.producer.empty()) {
            inf.generated.push_back(ident::GeneratedInput{req.producers.at(a.producer), a.text});
            continue;
        }
        auto id = ident::IdentifyFile(root, a.text, &index_);
        if (auto* e = std::get_if<std::string>(&id)) {
            res.error = std::format("{}: the file {}", req.name, *e);
            return res;
        }
        inf.inputs.push_back(std::get<ident::FileId>(id));
    }
    for (const auto& field : publish::Influences(rj)) {
        ident::Arg arg;
        for (const auto& part : field) arg.push_back({ident::ArgPart::Kind::text, part, {}});
        inf.run.push_back(std::move(arg));
    }
    // The assets in their order, which the job attaches them in.
    {
        ident::Arg order;
        order.push_back({ident::ArgPart::Kind::text, "assets", {}});
        for (const auto& a : rj.assets) order.push_back({ident::ArgPart::Kind::text, a.text, {}});
        inf.run.push_back(std::move(order));
    }
    inf.caps = job.caps;  // the secret's name only (SANDBOX-007)
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe || req.inspect || req.lookup_only) return res;

    // The token, from the machine that runs the job (PUBLISH-001 rule 8,
    // SANDBOX-007 rule 2).
    Machine fallback;
    if (!machine_) fallback.name = machineName();
    const Machine& machine = machine_ ? *machine_ : fallback;
    SecretValue v = LookUpSecret(machine, rj.secret);
    if (!v.value) {
        res.error = std::format("{}: caps.secret.{}: {}", req.name, rj.secret, v.error);
        return res;
    }
    const std::vector<std::string> secretValues = {*v.value};

    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", ident::Hex(res.fingerprint).substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    // Stopped by a second interrupt, it is cancelled whatever failed
    // (ENGINE-003 rule 10).
    TransferStop stop(req.cancel);
    auto failed = [&](const std::string& why) {
        if (stop.Stopped()) {
            res.cancelled = true;
            res.error = std::format("{}: cancelled", req.name);
            print_(report("cancelled", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
            return res;
        }
        res.error = Redact(std::format("{}: {}", req.name, why), secretValues);
        print_(report("failed", req.name, seconds(std::chrono::steady_clock::now() - start), ""));
        return res;
    };
    debug(std::format("run {}", req.name));
    // Each asset's local copy, by its file name, which the assets' names
    // keep apart (rule 9).
    std::vector<std::string> files;
    for (const auto& a : rj.assets) {
        if (a.producer.empty()) {
            files.push_back(slash(root, a.text));
            continue;
        }
        std::string path = slash(slash(stage, "tmp"), publish::FileName(a.text));
        if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(a.producer)), a.text, path, cache::LocalCache::Place::link)) return failed(*e);
        files.push_back(std::move(path));
    }
    std::variant<publish::Released, std::string> released;
    {
        TransferScope transfer(transfers_, req.name, true);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        released = publish::Release(rj, files, *v.value, secretValues, o, [&](const std::string& line) { debug(Redact(line, secretValues)); });
    }
    if (auto* e = std::get_if<std::string>(&released)) return failed(*e);
    // Its line names the release's html_url and the numbers of assets
    // uploaded, replaced and kept (PUBLISH-001 rule 6).
    const auto& r = std::get<publish::Released>(released);
    res.detail = std::format("{} {} uploaded, {} replaced, {} kept", r.html_url, r.uploaded, r.replaced, r.kept);
    if (print_published_) print_(report("succeeded", req.name + " " + res.detail, seconds(std::chrono::steady_clock::now() - start), ""));
    return res;
}

std::variant<std::shared_ptr<const Executor::CandidateSet>, std::monostate, std::string> Executor::candidateSet(const RunRequest& req, const std::string& root,
                                                                                                             const dsl::Value& srcdir,
                                                                                                             const dsl::Value* configured) {
    std::string srcFp = srcdir.producer.empty() ? std::string() : ident::Hex(req.producers.at(srcdir.producer));
    std::string cfgFp = configured ? ident::Hex(req.producers.at(configured->producer)) : std::string();
    std::string key = root + "\n" + srcdir.text + "\n" + srcdir.producer + "\n" + srcFp + "\n" + (configured ? configured->producer : std::string()) + "\n" + cfgFp;
    {
        std::lock_guard lock(mu_);
        if (auto it = candidateSets_.find(key); it != candidateSets_.end()) return it->second;
    }
    auto set = std::make_shared<CandidateSet>();
    auto fromArtifact = [&](const std::string& hex, const std::string& producer, const std::string& below) -> bool {
        if (!cache_.Contains(hex)) return false;
        auto a = cache_.Read(hex, !req.inspect);
        if (!std::holds_alternative<cache::Artifact>(a)) return false;
        for (const auto& f : std::get<cache::Artifact>(a).files) {
            if (f.path.starts_with(below)) set->files.emplace(producer + ":" + f.path, cache::ContentDigest(f));
        }
        return true;
    };
    if (srcdir.producer.empty()) {
        // Every file below srcdir, as the configure job's inputs (CMAKE-001).
        const std::string base = normal(slash(root, srcdir.text));
        filepath::WalkDir(base, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return filepath::SkipAll;
            const std::string p(at);
            if (p == base) return nullptr;
            if (d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
            if (d->Type().IsRegular()) set->files.emplace(canonicalRelative(p, root), p);
            return nullptr;
        });
    } else if (!fromArtifact(srcFp, srcdir.producer, srcdir.text)) {
        return std::monostate{};
    }
    if (configured && !fromArtifact(cfgFp, configured->producer, configured->text)) return std::monostate{};
    // Their paths, sorted (IDENT-002): one hash for them all, so that a
    // base fingerprint doesn't list every file of a large project.
    ident::Hasher h;
    ident::Encoder e(h);
    e.List(set->files.size());
    for (const auto& [k, v] : set->files) e.String(k);
    set->summary = std::format("{} candidates {}", set->files.size(), ident::Hex(h.Final()));
    std::lock_guard lock(mu_);
    return candidateSets_.emplace(key, std::move(set)).first->second;
}

std::shared_ptr<const std::vector<dsl::Value>> Executor::joinedCandidates(std::span<const dsl::Value> own,
                                                                          const std::shared_ptr<const std::vector<dsl::Value>>& shared) {
    // By what the candidates' keys and contents are found by: producer and
    // path. The values of one entry are those of the compile that made it.
    ident::Hasher h;
    ident::Encoder e(h);
    e.List(own.size());
    for (const auto& c : own) {
        e.String(c.producer);
        e.String(c.text);
    }
    const std::pair<const void*, ident::Digest> key{shared.get(), h.Final()};
    {
        std::lock_guard lock(candidateListsMu_);
        if (auto it = joinedCandidates_.find(key); it != joinedCandidates_.end()) return it->second.second;
    }
    auto joined = std::make_shared<std::vector<dsl::Value>>();
    joined->reserve(own.size() + shared->size());
    joined->insert(joined->end(), own.begin(), own.end());
    joined->insert(joined->end(), shared->begin(), shared->end());
    std::lock_guard lock(candidateListsMu_);
    return joinedCandidates_.emplace(key, std::pair(shared, std::shared_ptr<const std::vector<dsl::Value>>(std::move(joined)))).first->second.second;
}

Executor::CandidateView::CandidateView(std::span<const dsl::Value> values) {
    if (values.empty()) return;
    runs.push_back(values);
    ends.push_back(values.size());
}

Executor::CandidateView::CandidateView(const dsl::CowVector<dsl::Value>& list) {
    std::size_t n = 0;
    dsl::ForEachRun(list, [&](std::span<const dsl::Value> run) {
        if (run.empty()) return;
        n += run.size();
        runs.push_back(run);
        ends.push_back(n);
    });
}

const dsl::Value& Executor::CandidateView::operator[](std::size_t k) const {
    if (runs.size() == 1) return runs[0][k];
    const std::size_t r = static_cast<std::size_t>(std::upper_bound(ends.begin(), ends.end(), k) - ends.begin());
    return runs[r][k - (r == 0 ? 0 : ends[r - 1])];
}

std::string_view Executor::CandidateList::Key(std::size_t sorted) const {
    // Each key follows its tag of 9 bytes (ident::EncodedStrings).
    const std::size_t from = starts[sorted];
    const std::size_t to = sorted + 1 < starts.size() ? starts[sorted + 1] - 9 : encoded->size();
    return std::string_view(*encoded).substr(from, to - from);
}

std::optional<std::uint32_t> Executor::CandidateList::Find(std::string_view key) const {
    std::size_t lo = 0, hi = at.size();  // the first sorted key after it
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (key < Key(mid)) hi = mid;
        else lo = mid + 1;
    }
    if (lo == 0 || Key(lo - 1) != key) return std::nullopt;
    return at[lo - 1];
}

std::shared_ptr<const Executor::CandidateList> Executor::candidateList(const CandidateView& candidates, const std::string& root,
                                                                      const std::shared_ptr<const std::vector<dsl::Value>>& storage) {
    // The candidates are the whole of a shared, immutable storage: the list
    // made for it before, if any.
    const bool whole = storage != nullptr;
    if (whole) {
        std::lock_guard lock(candidateListsMu_);
        if (auto it = candidateListsByStorage_.find({storage.get(), root}); it != candidateListsByStorage_.end()) return it->second.second;
    }
    if (!whole) return candidateListByContent(candidates, root);
    // One compile of a task makes it, and the others wait for it: nothing
    // made it before their lookups when fingerprints are kept (IDENT-004).
    std::shared_ptr<gopp::sync::Mutex> making;
    {
        std::lock_guard lock(candidateListsMu_);
        auto& m = candidateListsMaking_[{storage.get(), root}];
        if (!m) m = std::make_shared<gopp::sync::Mutex>();
        making = m;
    }
    std::lock_guard one(*making);
    {
        std::lock_guard lock(candidateListsMu_);
        if (auto it = candidateListsByStorage_.find({storage.get(), root}); it != candidateListsByStorage_.end()) return it->second.second;
    }
    // Made for this storage alone: another storage of the same candidates
    // is rare, and the hash of their content costs as much as the list.
    std::shared_ptr<const CandidateList> list = makeCandidateList(candidates, root);
    {
        std::lock_guard lock(candidateListsMu_);
        candidateListsByStorage_.emplace(std::pair<const void*, std::string>(storage.get(), root), std::pair(storage, list));
    }
    return list;
}

// The build's candidates, each numbered once. A number is found under its
// shard's mutex; an element is read by its number without one, in chunks
// that stay where they are.
struct Executor::CandidateElements {
    struct Element {
        // Of its producer and path; of a workspace file's content too.
        ident::Digest hash{};
        enum class State : std::uint8_t { workspace, generated, unreadable } state = State::workspace;
        // A workspace one that isn't a file of the workspace index's
        // snapshot, such as one in a directory the walk doesn't list; the
        // directory of one that is (candidateDirs_).
        bool outside = false;
        std::uint32_t dir = 0;
        std::string producer, text;  // of a generated one
    };
    static constexpr std::uint32_t shardBits = 6, localBits = 22, chunkBits = 10;
    struct StringHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const { return std::hash<std::string_view>()(s); }
    };
    struct Shard {
        gopp::sync::Mutex mu;
        // Workspace files by path, generated ones by producer, a newline
        // and path.
        std::unordered_map<std::string, std::uint32_t, StringHash, std::equal_to<>> workspace, generated;
        std::array<std::atomic<Element*>, std::size_t(1) << (localBits - chunkBits)> chunks{};
        std::uint32_t count = 0;
    };
    std::array<Shard, std::size_t(1) << shardBits> shards;

    ~CandidateElements() {
        for (auto& s : shards) {
            for (auto& c : s.chunks) delete[] c.load(std::memory_order_relaxed);
        }
    }
    const Element& At(std::uint32_t id) const {
        const std::uint32_t local = id & ((std::uint32_t(1) << localBits) - 1);
        return shards[id >> localBits].chunks[local >> chunkBits].load(std::memory_order_acquire)[local & ((std::uint32_t(1) << chunkBits) - 1)];
    }
};

std::shared_ptr<Executor::CandidateElements> Executor::candidateElements(const std::string& root) {
    std::lock_guard lock(candidateListsMu_);
    auto& e = candidateElements_[root];
    if (!e) e = std::make_shared<CandidateElements>();
    return e;
}

std::optional<std::uint32_t> Executor::candidateId(CandidateElements& of, const std::string& root, const dsl::Value& c) {
    using Element = CandidateElements::Element;
    const bool generated = !c.producer.empty();
    std::string joined;
    if (generated) joined = c.producer + "\n" + c.text;
    const std::string_view key = generated ? std::string_view(joined) : std::string_view(c.text);
    const std::size_t shardOf = (CandidateElements::StringHash()(key) * 0x9e3779b97f4a7c15ull) >> (64 - CandidateElements::shardBits);
    auto& shard = of.shards[shardOf];
    {
        std::lock_guard lock(shard.mu);
        auto& ids = generated ? shard.generated : shard.workspace;
        if (auto it = ids.find(key); it != ids.end()) return it->second;
    }
    // Not under the mutex: the workspace index may read the file.
    Element el;
    ident::Hasher h;
    ident::Encoder e(h);
    e.String(c.producer);
    e.String(c.text);
    if (generated) {
        el.state = Element::State::generated;
        el.producer = c.producer;
        el.text = c.text;
    } else {
        const std::string file = slash(root, c.text);
        if (auto d = index_.Hash(file)) {
            e.Bytes(*d);
            if (const ident::IndexEntry* in = index_.SnapshotFile(file)) {
                const std::string_view path = in->path;
                const std::size_t slash = path.rfind('/');
                el.dir = candidateDir(slash == std::string_view::npos ? std::string_view() : path.substr(0, slash));
            } else {
                el.outside = true;
            }
        } else {
            el.state = Element::State::unreadable;
        }
    }
    el.hash = h.Final();
    std::lock_guard lock(shard.mu);
    auto& ids = generated ? shard.generated : shard.workspace;
    if (auto it = ids.find(key); it != ids.end()) return it->second;
    const std::uint32_t local = shard.count;
    if (local >> CandidateElements::localBits) return std::nullopt;  // more than the numbers hold
    auto& chunk = shard.chunks[local >> CandidateElements::chunkBits];
    Element* items = chunk.load(std::memory_order_relaxed);
    if (!items) {
        items = new Element[std::size_t(1) << CandidateElements::chunkBits];
        chunk.store(items, std::memory_order_release);
    }
    items[local & ((std::uint32_t(1) << CandidateElements::chunkBits) - 1)] = std::move(el);
    ++shard.count;
    const std::uint32_t id = static_cast<std::uint32_t>(shardOf << CandidateElements::localBits) | local;
    ids.emplace(std::string(key), id);
    return id;
}

std::shared_ptr<Executor::CandidateContent> Executor::candidateEntry(const void* storage, const std::string& root) {
    std::lock_guard lock(candidateListsMu_);
    auto& e = candidateContents_[{storage, root}];
    if (!e) e = std::make_shared<CandidateContent>();
    return e;
}

bool Executor::candidateIds(const std::shared_ptr<CandidateContent>& entry, const dsl::CowVector<dsl::Value>* list,
                            std::span<const dsl::Value> candidates, const std::string& root, CandidateElements& of) {
    using Lazy = dsl::LazyVector<dsl::Value>;
    if (entry->idsMade.load(std::memory_order_acquire)) return !entry->idsFailed;
    auto number = [&](CandidateContent& e, std::span<const dsl::Value> values) {
        for (const dsl::Value& c : values) {
            auto id = candidateId(of, root, c);
            if (!id) {
                e.idsFailed = true;
                return;
            }
            e.ids.push_back(*id);
        }
    };
    const Lazy* lazy = list ? list->Pieces() : nullptr;
    if (!lazy) {
        std::lock_guard lock(entry->idsMu);
        if (!entry->idsMade.load(std::memory_order_relaxed)) {
            if (list) candidates = list->Get();
            entry->ids.reserve(candidates.size());
            number(*entry, candidates);
            entry->idsMade.store(true, std::memory_order_release);
        }
        return !entry->idsFailed;
    }
    // A list that is kept as what it adds to another: the numbers of the
    // lists below it first, the deepest first, and then its own values'.
    // The entries of those hold no storage: the list above them does.
    auto entryOf = [&](const Lazy* n) { return candidateEntry(static_cast<const std::vector<dsl::Value>*>(n), root); };
    std::vector<std::pair<const Lazy*, std::shared_ptr<CandidateContent>>> todo;
    todo.emplace_back(lazy, entry);
    while (!todo.empty()) {
        const Lazy* n = todo.back().first;
        const std::shared_ptr<CandidateContent> e = todo.back().second;
        if (e->idsMade.load(std::memory_order_acquire)) {
            todo.pop_back();
            continue;
        }
        bool below = false;
        for (const auto& p : n->Pieces()) {
            if (!p.base) continue;
            auto b = entryOf(p.base);
            if (!b->idsMade.load(std::memory_order_acquire)) {
                todo.emplace_back(p.base, std::move(b));
                below = true;
                break;
            }
        }
        if (below) continue;
        std::lock_guard lock(e->idsMu);
        if (!e->idsMade.load(std::memory_order_relaxed)) {
            e->ids.reserve(n->Count());
            for (const auto& p : n->Pieces()) {
                if (e->idsFailed) break;
                if (!p.base) {
                    number(*e, p.own);
                    continue;
                }
                const auto b = entryOf(p.base);
                if (b->idsFailed || p.start > b->ids.size() || p.count > b->ids.size() - p.start) {
                    e->idsFailed = true;
                    break;
                }
                e->ids.insert(e->ids.end(), b->ids.begin() + p.start, b->ids.begin() + p.start + p.count);
            }
            e->idsMade.store(true, std::memory_order_release);
        }
        todo.pop_back();
    }
    return !entry->idsFailed;
}

std::optional<ident::Digest> Executor::candidateContent(const dsl::CowVector<dsl::Value>& list, const std::string& root,
                                                        const std::map<std::string, ident::Digest>* producers, CandidateDirs* dirs) {
    std::shared_ptr<CandidateContent> entry;
    {
        std::lock_guard lock(candidateListsMu_);
        auto& e = candidateContents_[{list.Id(), root}];
        if (!e) e = std::make_shared<CandidateContent>();
        if (e->list.empty()) e->list = list;  // an entry made for the list above it holds none
        entry = e;
    }
    return candidateContentOf(entry, &list, {}, root, producers, dirs);
}

std::optional<ident::Digest> Executor::candidateContent(std::span<const dsl::Value> candidates, const std::string& root,
                                                        const std::map<std::string, ident::Digest>* producers, CandidateDirs* dirs) {
    return candidateContentOf(std::make_shared<CandidateContent>(), nullptr, candidates, root, producers, dirs);
}

std::optional<ident::Digest> Executor::candidateContentOf(const std::shared_ptr<CandidateContent>& entry, const dsl::CowVector<dsl::Value>* list,
                                                          std::span<const dsl::Value> candidates, const std::string& root,
                                                          const std::map<std::string, ident::Digest>* producers, CandidateDirs* dirs) {
    // Where its workspace candidates are, which is made with their hash and
    // doesn't change: read once that is made.
    struct Tell {
        const CandidateContent& entry;
        CandidateDirs* dirs;
        ~Tell() {
            if (!dirs) return;
            if (entry.outside) dirs->in_snapshot = false;
            dirs->ids.insert(dirs->ids.end(), entry.dirs.begin(), entry.dirs.end());
            dirs->producers.insert(dirs->producers.end(), entry.generatedBy.begin(), entry.generatedBy.end());
        }
    } tell{*entry, dirs};
    using Element = CandidateElements::Element;
    // One compile of a task computes it; the others wait for it.
    // A list with no generated candidate, once made, is the same for the
    // rest of the build: read without waiting for the compiles that are
    // reading it too.
    if (entry->final.load(std::memory_order_acquire)) return producers ? std::optional(entry->workspace) : std::nullopt;
    const std::shared_ptr<CandidateElements> elements = candidateElements(root);
    std::lock_guard computing(entry->mu);
    if (!entry->prepared) {
        // Every candidate's producer and path, and the content of those of
        // the workspace: what needs no producer's fingerprint. Each
        // candidate by the hash of those, which is made once in a build
        // however many lists hold it.
        entry->prepared = true;
        if (!candidateIds(entry, list, candidates, root, *elements)) {
            entry->unreadable = true;
        } else {
            ident::Hasher h;
            ident::Encoder e(h);
            e.List(entry->ids.size());
            std::string hashes;
            hashes.reserve(64 * sizeof(ident::Digest));
            for (std::uint32_t k = 0; k < entry->ids.size(); ++k) {
                const Element& el = elements->At(entry->ids[k]);
                if (el.state == Element::State::unreadable) {
                    entry->unreadable = true;
                    break;
                }
                if (el.state == Element::State::generated) {
                    entry->generated.push_back(k);
                    if (entry->generatedBy.empty() || entry->generatedBy.back() != el.producer) entry->generatedBy.push_back(el.producer);
                }
                if (el.outside) entry->outside = true;
                else if (el.state == Element::State::workspace && (entry->dirs.empty() || entry->dirs.back() != el.dir)) entry->dirs.push_back(el.dir);
                hashes.append(reinterpret_cast<const char*>(el.hash.data()), el.hash.size());
                if (hashes.size() >= 64 * sizeof(ident::Digest)) {
                    h.Update(hashes);
                    hashes.clear();
                }
            }
            h.Update(hashes);
            entry->workspace = h.Final();
            std::sort(entry->dirs.begin(), entry->dirs.end());
            entry->dirs.erase(std::unique(entry->dirs.begin(), entry->dirs.end()), entry->dirs.end());
            std::sort(entry->generatedBy.begin(), entry->generatedBy.end());
            entry->generatedBy.erase(std::unique(entry->generatedBy.begin(), entry->generatedBy.end()), entry->generatedBy.end());
        }
        if (!entry->unreadable && entry->generated.empty()) entry->final.store(true, std::memory_order_release);
    }
    if (entry->unreadable || !producers) return std::nullopt;
    if (entry->generated.empty()) return entry->workspace;
    if (entry->hash) {
        bool same = true;
        for (const auto& [producer, fp] : entry->producers) {
            auto it = producers->find(producer);
            if (it == producers->end() || it->second != fp) same = false;
        }
        if (same) return entry->hash;
        entry->hash.reset();
    }
    // Then the contents of the generated ones, in their producers'
    // artifacts.
    entry->producers.clear();
    ident::Hasher h;
    ident::Encoder e(h);
    e.Bytes(entry->workspace);
    const std::string* last = nullptr;
    const ArtifactFiles* files = nullptr;
    std::map<std::string, std::shared_ptr<const ArtifactFiles>> artifacts;  // producer -> its files
    for (std::uint32_t k : entry->generated) {
        const Element& c = elements->At(entry->ids[k]);
        if (!last || *last != c.producer) {
            auto it = artifacts.find(c.producer);
            if (it == artifacts.end()) {
                auto fp = producers->find(c.producer);
                if (fp == producers->end()) return std::nullopt;
                auto read = artifactFiles(fp->second);
                if (!read) return std::nullopt;
                it = artifacts.emplace(c.producer, std::move(read)).first;
                entry->producers.emplace_back(c.producer, fp->second);
            }
            last = &c.producer;
            files = it->second.get();
        }
        auto f = files->find(c.text);
        if (f == files->end()) return std::nullopt;
        e.Bytes(f->second);
    }
    entry->hash = h.Final();
    return entry->hash;
}

std::shared_ptr<const Executor::ArtifactFiles> Executor::artifactFiles(const ident::Digest& fingerprint) {
    std::shared_ptr<ArtifactRead> entry;
    {
        std::lock_guard lock(candidateListsMu_);
        auto& e = artifactReads_[fingerprint];
        if (!e) e = std::make_shared<ArtifactRead>();
        entry = e;
    }
    std::lock_guard reading(entry->mu);
    if (entry->files) return entry->files;
    auto a = cache_.Read(ident::Hex(fingerprint), true);
    auto* art = std::get_if<cache::Artifact>(&a);
    if (!art) return nullptr;  // read again once it is there
    auto files = std::make_shared<ArtifactFiles>();
    files->reserve(art->files.size());
    for (const auto& f : art->files) files->insert_or_assign(f.path, cache::ContentDigest(f));
    std::vector<const ArtifactFiles::value_type*> byPath;
    byPath.reserve(files->size());
    for (const auto& f : *files) byPath.push_back(&f);
    std::sort(byPath.begin(), byPath.end(), [](const auto* a, const auto* b) { return a->first < b->first; });
    ident::Hasher h;
    ident::Encoder e(h);
    e.List(byPath.size());
    for (const auto* f : byPath) {
        e.String(f->first);
        e.Bytes(f->second);
    }
    entry->content = h.Final();
    entry->files = std::move(files);
    return entry->files;
}

std::optional<ident::Digest> Executor::ArtifactContent(const ident::Digest& fingerprint) {
    if (!artifactFiles(fingerprint)) return std::nullopt;
    std::shared_ptr<ArtifactRead> entry;
    {
        std::lock_guard lock(candidateListsMu_);
        entry = artifactReads_.at(fingerprint);
    }
    std::lock_guard reading(entry->mu);
    if (!entry->files) return std::nullopt;
    return entry->content;
}

std::shared_ptr<const Executor::CandidateList> Executor::candidateListByContent(const CandidateView& candidates, const std::string& root) {
    // By the candidates' producers and paths, and the root their paths are
    // relative to.
    ident::Hasher h;
    ident::Encoder e(h);
    e.String(root);
    e.List(candidates.size());
    candidates.Each([&](std::size_t, const dsl::Value& c) {
        e.String(c.producer);
        e.String(c.text);
        return true;
    });
    const ident::Digest id = h.Final();
    {
        std::lock_guard lock(candidateListsMu_);
        if (auto it = candidateLists_.find(id); it != candidateLists_.end()) return it->second;
    }
    auto list = makeCandidateList(candidates, root);
    std::lock_guard lock(candidateListsMu_);
    return candidateLists_.emplace(id, std::move(list)).first->second;
}

std::shared_ptr<const Executor::CandidateList> Executor::makeCandidateList(const CandidateView& candidates, const std::string& root) {
    auto list = std::make_shared<CandidateList>();
    // A candidate's key in include records: a workspace file's path, a
    // generated one's producer, a colon and its path. Sorted as those
    // strings sort, without making them.
    std::vector<const dsl::Value*> values;
    values.reserve(candidates.size());
    std::size_t bytes = 0;
    candidates.Each([&](std::size_t, const dsl::Value& c) {
        values.push_back(&c);
        bytes += c.text.size() + (c.producer.empty() ? 0 : c.producer.size() + 1);
        return true;
    });
    auto before = [&](std::uint32_t a, std::uint32_t b) {
        const dsl::Value& x = *values[a];
        const dsl::Value& y = *values[b];
        if (x.producer.empty() && y.producer.empty()) return x.text < y.text;
        auto key = [](const dsl::Value& v) { return v.producer.empty() ? v.text : v.producer + ":" + v.text; };
        return key(x) < key(y);
    };
    std::vector<std::uint32_t> order(values.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), before);
    std::string encoded;
    encoded.reserve(ident::EncodedStringsSize(values.size(), bytes));
    ident::AppendEncodedList(encoded, values.size());
    list->starts.reserve(order.size());
    for (std::uint32_t k : order) {
        const dsl::Value& c = *values[k];
        list->starts.push_back(encoded.size() + 9);
        if (c.producer.empty()) ident::AppendEncodedString(encoded, {c.text});
        else ident::AppendEncodedString(encoded, {c.producer, ":", c.text});
    }
    list->encoded = std::make_shared<const std::string>(std::move(encoded));
    list->at = std::move(order);
    for (std::uint32_t k = 0; k < values.size(); ++k) {
        const dsl::Value& c = *values[k];
        if (!c.producer.empty()) {
            list->checked.push_back(k);
            continue;
        }
        const ident::IndexEntry* f = index_.SnapshotFile(slash(root, c.text));
        if (f && !f->unreadable) continue;
        list->checked.push_back(k);
        if (f) break;  // unreadable: the compile fails here
    }
    return list;
}

namespace {

// p, a workspace path, relative to ws instead (DSL-022).
std::string relocatePath(const std::string& p, const std::string& ws) {
    if (p == ws) return std::string();
    if (p.starts_with(ws + "/")) return p.substr(ws.size() + 1);
    std::vector<std::string> a, b;
    a = elements(p);
    b = elements(ws);
    std::size_t common = 0;
    while (common < a.size() && common < b.size() && a[common] == b[common]) ++common;
    std::string out;
    for (std::size_t k = common; k < b.size(); ++k) out += (out.empty() ? "" : "/") + std::string("..");
    for (std::size_t k = common; k < a.size(); ++k) out += (out.empty() ? "" : "/") + a[k];
    return out;
}

// Every workspace path in v, relative to ws; paths of generated files are
// relative to their producers' ${out} and stay.
void relocate(dsl::Value& v, const std::string& ws) {
    if (v.kind == dsl::Value::Kind::path && v.producer.empty()) v.text = relocatePath(v.text, ws);
    if (!v.segments.empty()) {
        for (auto& s : v.segments.Mut()) {
            if (s.kind == dsl::Segment::Kind::path && s.producer.empty()) s.text = relocatePath(s.text, ws);
        }
    }
    if (!v.items.empty()) {
        for (auto& item : v.items.Mut()) relocate(item, ws);
    }
    if (!v.entries.empty()) {
        for (auto& [k, e] : v.entries.Mut()) relocate(e, ws);
    }
}

}  // namespace

std::unique_ptr<RelocatedRequest> Relocate(const RunRequest& in) {
    const std::string& ws = in.workspace;
    auto out = std::make_unique<RelocatedRequest>();
    out->req = in;
    if (in.job) out->job = *in.job;
    out->req.job = in.job ? &out->job : nullptr;
    dsl::DeclaredJob& job = out->job;
    RunRequest& req = out->req;
    for (auto& v : job.inputs.Own()) relocate(v, ws);
    for (auto& v : job.candidates.Mut()) relocate(v, ws);
    for (auto& v : job.run.Mut()) relocate(v, ws);
    for (auto& [name, lines] : job.files) {
        for (auto& v : lines) relocate(v, ws);
    }
    for (auto& [name, v] : job.fields) relocate(v, ws);
    req.task_dir = relocatePath(in.task_dir, ws);
    for (auto& [k, v] : req.params) relocate(v, ws);
    for (auto& [k, v] : req.config_reads) relocate(v, ws);
    for (auto& [name, tf] : req.tools) {
        if (tf.program) relocate(*tf.program, ws);
        for (auto& [prog, v] : tf.programs) relocate(v, ws);
        for (auto& v : tf.files) relocate(v, ws);
    }
    auto relocateEnv = [&](std::vector<ExportedEnv>& env) {
        for (auto& x : env) {
            for (auto& v : x.values) relocate(v, ws);
        }
    };
    relocateEnv(req.exported_env);
    if (req.task_toolchain) relocateEnv(req.task_toolchain->env);
    // Workspace files of dependencies' artifacts are staged by their paths.
    std::map<std::string, std::string> staged;
    for (const auto& [key, at] : in.staged.Each()) {
        auto nl = key.find('\n');
        std::string producer = key.substr(0, nl);
        std::string text = nl == std::string::npos ? std::string() : key.substr(nl + 1);
        staged.emplace(producer.empty() ? StagedKey(producer, relocatePath(text, ws)) : key, at);
    }
    req.staged = std::move(staged);
    return out;
}

RunResult Executor::Run(const RunRequest& req) {
    if (req.workspace.empty()) return run(req, root_);
    auto relocated = Relocate(req);
    return run(relocated->req, slash(root_, req.workspace));
}

void Executor::PrepareCandidates(const dsl::DeclaredJob& job, const std::string& workspace) {
    // As run's compile finds its candidates, without relocation.
    if (!workspace.empty() || (job.kind != "cxx.compile" && job.kind != "cxx.pch") || job.inputs.size() < 2) return;
    const dsl::CowVector<dsl::Value>& tail = job.inputs.Tail();
    if (tail.empty()) return;
    const bool whole = job.inputs.size() - tail.size() == 1;
    // With kept fingerprints (IDENT-004), what their lookups need first is
    // the hash of the candidates' contents; the list only if one of them
    // has no fingerprint kept. The contents of generated candidates wait
    // for the lookup, which knows their producers' fingerprints. A shared
    // list that is kept as what it adds to another isn't made for it.
    if (keptFps_ && whole) {
        (void)candidateContent(tail, root_, nullptr);
        return;
    }
    // The compile's own candidates before the shared list, as run joins
    // them: one storage for the compiles with the same ones.
    // A shared list that is the whole of them isn't made for their list
    // either.
    if (whole) {
        (void)candidateList(CandidateView(tail), root_, tail.Hold());
        return;
    }
    const std::shared_ptr<const std::vector<dsl::Value>> list = joinedCandidates(job.inputs.Head().subspan(1), tail.Share());
    if (keptFps_) {
        (void)candidateContent(dsl::CowVector<dsl::Value>(list), root_, nullptr);
        return;
    }
    (void)candidateList(CandidateView(std::span<const dsl::Value>(*list)), root_, list);
}

namespace {

// Where jolt compdb names the paths of a compile's staging directory, on
// the client (IDE-002 rule 6): a workspace file staged by name at its real
// path in the workspace; every other path below the staging directory's
// deps, out, tmp and home below .jolt/compdb; any other path as it is.
class CompdbPaths {
public:
    CompdbPaths(const RunRequest& req, const std::string& root, const std::string& stage, cache::LocalCache& cache, const std::string& wsRoot = {},
                bool imageRoot = false)
        : c_(*req.compdb), root_(root), ws_root_(wsRoot), stage_(stage), deps_(slash(stage, "deps")) {
        if (imageRoot) rootAt_ = slash(slash(c_.dir, c_.own.substr(0, c_.own.find('/'))), "root");
        for (const auto& [id, fp] : req.producers) {
            const std::string hex = ident::Hex(fp);
            auto it = c_.producers.find(id);
            if (it != c_.producers.end()) hexDirs_.emplace(hex, it->second);
            filesDirs_.emplace(normal(cache.FilesDir(hex)), hex);
        }
        for (const auto& [key, where] : req.staged.Each()) {
            auto nl = key.find('\n');
            if (nl == std::string::npos) continue;
            std::string w = where;
            while (w.ends_with("/")) w.pop_back();
            if (nl == 0) ws_.emplace(w, key.substr(1));
            else generated_.insert(w);
        }
    }

    // The path p of the staging directory, below or at one of its
    // directories, where the database names it; p itself if it is none.
    std::string Map(const std::string& p) const {
        if (auto r = below(p, deps_)) {
            // A workspace file or directory staged by name, with no
            // generated file staged at or below it.
            for (std::size_t end = r->size();;) {
                const std::string a = r->substr(0, end);
                if (auto it = ws_.find(a); it != ws_.end() && !holdsGenerated(a)) return slash(root_, it->second) + r->substr(end);
                end = a.rfind('/');
                if (end == std::string::npos || end == 0) break;
            }
            const std::string first = r->substr(0, r->find('/'));
            if (auto it = hexDirs_.find(first); it != hexDirs_.end()) return slash(c_.dir, it->second) + r->substr(first.size());
            return r->empty() ? c_.dir : slash(c_.dir, *r);
        }
        for (auto [name, to] : {std::pair{"out", ".out"}, std::pair{"tmp", ".tmp"}, std::pair{"home", ".home"}}) {
            if (auto r = below(p, slash(stage_, name))) {
                std::string at = slash(slash(c_.dir, c_.own), to);
                if (std::string_view(name) == "tmp") at = slash(at, c_.tmp);
                return r->empty() ? at : slash(at, *r);
            }
        }
        return p;
    }

    // s with every path below the staging directory in it mapped (Map):
    // such a path ends at a character that a path in an argument doesn't
    // hold, as -I<path> and -ffile-prefix-map=<path>=<to> give them.
    std::string MapText(const std::string& s) const {
        std::string out;
        std::size_t k = 0;
        for (std::size_t at; (at = s.find(stage_, k)) != std::string::npos;) {
            const std::size_t after = at + stage_.size();
            if (after < s.size() && s[after] != '/') {
                out += s.substr(k, after - k);
                k = after;
                continue;
            }
            std::size_t end = s.find_first_of(" \t\n=,:;\"'", after);
            if (end == std::string::npos) end = s.size();
            out += s.substr(k, at - k);
            out += Map(normal(s.substr(at, end - at)));
            k = end;
        }
        return out + s.substr(k);
    }

    // For a configuration with a root (SANDBOX-008): an absolute path that
    // is neither in a workspace nor below .jolt/compdb, such as the
    // driver, the image's include directories or its sysroot, is that
    // path below the image's root placed at <config>/root (IDE-002 rule
    // 8); in an argument, the path it is or that follows an option that
    // takes one. a itself without a root.
    std::string MapRoot(const std::string& a) const {
        if (rootAt_.empty()) return a;
        if (a.starts_with("/")) return rootPath(a);
        static const char* options[] = {"-isystem", "-idirafter", "-iquote", "-isysroot", "-iprefix", "-iwithprefix", "-iwithprefixbefore", "-include",
                                        "-imacros", "--sysroot=", "-fmodule-file=", "-specs=", "-I", "-B", "-L"};
        for (const char* o : options) {
            const std::string_view opt(o);
            if (a.size() > opt.size() && a.starts_with(opt) && a[opt.size()] == '/') return std::string(opt) + rootPath(a.substr(opt.size()));
        }
        return a;
    }
    // Where the image's root is placed below .jolt/compdb; empty without one.
    std::string RootAt() const { return rootAt_.empty() ? std::string() : *below(rootAt_, c_.dir); }

    // Below .jolt/compdb, the path where p is placed; none if the database
    // doesn't name it there.
    std::optional<std::string> Placed(const std::string& p) const {
        auto r = below(Map(p), c_.dir);
        if (!r || r->empty()) return std::nullopt;
        return *r;
    }

    // The artifact whose files a view shows, in hex; none if it is none
    // of a producer's.
    std::optional<std::string> ArtifactOf(const std::string& filesDir) const {
        auto it = filesDirs_.find(normal(filesDir));
        if (it == filesDirs_.end()) return std::nullopt;
        return it->second;
    }

private:
    std::string rootPath(const std::string& p) const {
        const std::string n = normal(p);
        for (const std::string* d : {&root_, &ws_root_, &c_.dir}) {
            if (!d->empty() && below(n, *d)) return p;
        }
        return slash(rootAt_, n.substr(1));
    }
    static std::optional<std::string> below(const std::string& p, const std::string& dir) {
        if (p == dir) return std::string();
        if (p.size() > dir.size() && p.starts_with(dir) && p[dir.size()] == '/') return p.substr(dir.size() + 1);
        return std::nullopt;
    }
    bool holdsGenerated(const std::string& a) const {
        auto it = generated_.lower_bound(a);
        return it != generated_.end() && (*it == a || it->starts_with(a + "/"));
    }

    const CompdbRequest& c_;
    std::string root_, ws_root_, stage_, deps_;
    std::string rootAt_;  // where an image's root is placed, or empty
    std::map<std::string, std::string> hexDirs_;    // a producer's artifact, in hex -> its directory below .jolt/compdb
    std::map<std::string, std::string> filesDirs_;  // the local cache's directory of a producer's files -> the artifact, in hex
    std::map<std::string, std::string> ws_;         // below deps -> the workspace path staged there
    std::set<std::string> generated_;               // below deps: where generated paths are staged
};

// A gcc or clang toolchain's system include directories, right after the
// driver, so that a tool that reads the entry finds the toolchain's headers
// without running the driver, and as options the driver accepts, so that a
// tool that runs it with the entry's arguments can (IDE-002 rule 7): gcc's
// after -nostdinc; clang's after its target and -nostdlibinc, which keeps
// its builtin headers. The kind is the toolchain's as declared (DSL-016,
// CXX-004). An msvc compile's are on its command line already. A C compile's are the C
// driver's, a C++ compile's the C++ driver's: by the source's language, or
// else by the driver. Inside an image, the entry's paths below its root
// placed under .jolt/compdb (rule 8).
void compdbToolchain(CompdbEntry& e, const CompdbPaths& paths, const ident::ToolchainSpec& tc, const std::string& driver, const std::string& source,
                     const std::string& imageRootfs) {
    if ((tc.kind == "gcc" || tc.kind == "clang") && !e.arguments.empty() && (driver == tc.cc || driver == tc.cxx)) {
        std::optional<std::string> language;
        if (!source.empty()) language = cxx::LanguageOf(source);
        const bool c = language == "c" || (language != "c++" && driver == tc.cc);
        std::vector<std::string> added;
        if (tc.kind == "clang") {
            if (!tc.target.empty()) added.push_back("--target=" + tc.target);
            added.push_back("-nostdlibinc");
        } else {
            added.push_back("-nostdinc");
        }
        for (const auto& d : c ? tc.c_include_dirs : tc.include_dirs) {
            added.push_back("-isystem");
            added.push_back(paths.MapText(d));
        }
        e.arguments.insert(e.arguments.begin() + 1, added.begin(), added.end());
    }
    if (!imageRootfs.empty()) {
        for (auto& a : e.arguments) a = paths.MapRoot(a);
        e.placements.push_back(CompdbPlacement{CompdbPlacement::Kind::tree, paths.RootAt(), {}, imageRootfs});
    }
}

// The words of a /bin/sh command line, split as the shell splits them, with
// its quotes and backslashes removed; each command of a list (;, &&, ||, |)
// separately. Whatever else the shell would expand is kept as it is.
std::vector<std::vector<std::string>> shellWords(const std::string& cmd) {
    std::vector<std::vector<std::string>> out(1);
    std::string w;
    bool in = false;  // a word is started
    auto end = [&] {
        if (in) out.back().push_back(std::exchange(w, {}));
        in = false;
    };
    for (std::size_t k = 0; k < cmd.size(); ++k) {
        const char c = cmd[k];
        if (c == ' ' || c == '\t' || c == '\n') {
            end();
        } else if (c == '\'') {
            in = true;
            for (++k; k < cmd.size() && cmd[k] != '\''; ++k) w += cmd[k];
        } else if (c == '"') {
            in = true;
            for (++k; k < cmd.size() && cmd[k] != '"'; ++k) {
                if (cmd[k] == '\\' && k + 1 < cmd.size() && std::string_view("\"\\$`\n").find(cmd[k + 1]) != std::string_view::npos) ++k;
                w += cmd[k];
            }
        } else if (c == '\\' && k + 1 < cmd.size()) {
            in = true;
            w += cmd[++k];
        } else if (c == ';' || c == '|' || c == '&') {
            end();
            if (k + 1 < cmd.size() && cmd[k + 1] == c) ++k;
            if (!out.back().empty()) out.emplace_back();
        } else {
            in = true;
            w += c;
        }
    }
    end();
    if (out.back().empty() && out.size() > 1) out.pop_back();
    return out;
}

// The entry of an imported compile of rule.cmake's or rule.meson's native
// mode (CMAKE-002, MESON-002), an edge with deps = gcc and a depfile, staged
// at stage, cmd its command for /bin/sh: its words, those of the command
// that runs the toolchain's driver, with the fixed paths of its source,
// build and dependency directories named where they are on the client:
// srcdir in the workspace, or placed as its artifact; the build directory
// assembled below .jolt/compdb/<config>/<task>/.out/build from the configure
// job's artifact and the outputs of the imported jobs it reads; the
// dependencies' files it reads below .jolt/compdb (IDE-002 rules 5, 6).
CompdbEntry compdbEdgeEntry(const RunRequest& req, const dsl::DeclaredJob& job, const std::string& root, const std::string& stage, const std::string& cmd,
                            const dsl::Value& srcdir, const dsl::Value* configured, const std::vector<CompdbPlacement>& staged,
                            cache::LocalCache& cache, const ident::ToolchainSpec& tc, const std::string& wsRoot, const std::string& imageRootfs) {
    namespace native = cmake::native;
    const CompdbRequest& c = *req.compdb;
    const CompdbPaths paths(req, root, stage, cache, wsRoot, !imageRootfs.empty());
    CompdbEntry e;
    // The artifact of a producer, placed where the entries name it.
    auto placedArtifact = [&](const std::string& producer) -> std::string {
        auto it = c.producers.find(producer);
        const std::string at = it != c.producers.end() ? it->second : slash(c.own, ".out");
        e.placements.push_back(CompdbPlacement{CompdbPlacement::Kind::artifact, at, ident::Hex(req.producers.at(producer)), {}});
        return slash(c.dir, at);
    };
    std::string src;
    if (srcdir.producer.empty()) src = normal(slash(root, srcdir.text));
    else src = normal(slash(placedArtifact(srcdir.producer), srcdir.text));
    const std::string ownOut = slash(slash(c.dir, c.own), ".out");
    const std::string build = slash(ownOut, "build");
    if (configured) placedArtifact(configured->producer);
    // The fixed paths in a word, where a path starts: the word's start, or
    // after an option's name or an =.
    auto fixedPath = [&](const std::string& p) -> std::optional<std::string> {
        auto under = [&](const char* dir) -> std::optional<std::string> {
            const std::string_view d(dir);
            if (p == d) return std::string();
            if (p.size() > d.size() && p.starts_with(d) && p[d.size()] == '/') return p.substr(d.size());
            return std::nullopt;
        };
        if (auto r = under(native::SourceDir)) return src + *r;
        if (auto r = under(native::BuildDir)) return build + *r;
        if (auto r = under(native::DepsDir)) return paths.Map(normal(slash(stage, "deps") + *r));
        return std::nullopt;
    };
    auto mapWord = [&](const std::string& w) {
        if (auto m = fixedPath(w)) return *m;
        // -I/jolt/build, -isystem/jolt/deps/..., --sysroot=/jolt/...
        for (std::size_t at = w.find("/jolt/"); at != std::string::npos && at > 0; at = std::string::npos) {
            const std::string before = w.substr(0, at);
            const bool option = before.starts_with("-") && std::all_of(before.begin() + 1, before.end(), [](char ch) {
                return std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' || ch == '=';
            });
            if (!option) break;
            if (auto m = fixedPath(w.substr(at))) return before + *m;
        }
        return paths.MapText(w);
    };
    auto lists = shellWords(cmd);
    std::vector<std::string>* words = &lists.front();
    for (auto& l : lists) {
        if (!l.empty() && (l.front() == tc.cc || l.front() == tc.cxx)) {
            words = &l;
            break;
        }
    }
    const std::string driver = words->empty() ? std::string() : words->front();
    // A path relative to the build directory, where the command runs, as
    // Meson gives its sources (../src/a.c), absolute (rule 5).
    auto absolute = [&](const std::string& p) { return p.starts_with("/") ? p : normal(slash(native::BuildDir, p)); };
    // The options whose next word is a path, and those whose next word is
    // something else; the options that a path follows in the same word.
    static const std::set<std::string> pathNext = {"-I", "-isystem", "-iquote", "-idirafter", "-include", "-imacros", "-o", "-MF",
                                                   "-c", "-isysroot", "--sysroot", "-L", "-B"};
    static const std::set<std::string> otherNext = {"-MT", "-MQ", "-D", "-U", "-x", "-Xclang", "-Xpreprocessor", "-arch", "-target"};
    static const char* pathJoined[] = {"-isystem", "-iquote", "-idirafter", "-isysroot", "--sysroot=", "-I", "-L", "-B"};
    std::string file;
    for (std::size_t k = 0; k < words->size(); ++k) {
        const std::string& w = (*words)[k];
        const std::string prev = k ? (*words)[k - 1] : std::string();
        std::string m = w;
        if (k == 0 || otherNext.contains(prev)) {
            m = mapWord(w);
        } else if (pathNext.contains(prev)) {
            m = mapWord(absolute(w));
            if (prev == "-c") file = m;
        } else if (w.starts_with("-")) {
            m = mapWord(w);
            for (const char* o : pathJoined) {
                const std::string_view opt(o);
                if (w.size() > opt.size() && w.starts_with(opt) && w[opt.size()] != '/') {
                    m = std::string(opt) + mapWord(absolute(w.substr(opt.size())));
                    break;
                }
            }
        } else if (w.starts_with(".")) {
            m = mapWord(absolute(w));
        } else {
            m = mapWord(w);
        }
        e.arguments.push_back(m);
    }
    compdbToolchain(e, paths, tc, driver, file, imageRootfs);
    e.directory = build;
    // Its source: the word after -c, or its first input.
    e.file = file;
    if (e.file.empty() && !job.inputs.empty()) {
        const dsl::Value& in = job.inputs[0];
        if (in.producer.empty()) e.file = normal(slash(root, in.text));
        else e.file = paths.Map(normal(slash(slash(stage, "out"), in.text)));
    }
    if (!job.outputs.empty()) e.output = normal(slash(ownOut, job.outputs[0]));
    // The outputs of the imported jobs it reads, in the build directory.
    for (const auto& in : job.inputs) {
        if (in.producer.empty() || in.producer == srcdir.producer || (configured && in.producer == configured->producer)) continue;
        auto it = req.producers.find(in.producer);
        if (it == req.producers.end()) continue;
        bool dependency = std::any_of(staged.begin(), staged.end(), [&](const CompdbPlacement& p) { return p.fp == ident::Hex(it->second); });
        if (dependency) continue;
        e.placements.push_back(CompdbPlacement{CompdbPlacement::Kind::file, slash(slash(c.own, ".out"), in.text), ident::Hex(it->second), in.text});
    }
    // The dependencies' files it reads, where they are staged.
    for (const auto& st : staged) {
        auto placed = paths.Placed(st.at);
        if (!placed) continue;
        CompdbPlacement p = st;
        p.at = *placed;
        e.placements.push_back(std::move(p));
    }
    return e;
}

// The entry of a compile staged at stage, with argv its command there and
// cwd its working directory, and what it names below .jolt/compdb: the
// views of its staging directory, the files staged in it otherwise
// (staged), and the files Jolt wrote in its temp directory, whose paths as
// the job sees them start with jobDir, if not empty (IDE-002 rules 5, 6).
CompdbEntry compdbEntry(const RunRequest& req, const dsl::DeclaredJob& job, const std::string& root, const std::string& stage,
                        const std::vector<std::string>& argv, const std::string& cwd,
                        const std::vector<std::pair<std::string, std::string>>& views, const std::vector<CompdbPlacement>& staged,
                        cache::LocalCache& cache, const std::string& jobDir, const ident::ToolchainSpec& tc, const std::string& wsRoot,
                        const std::string& imageRootfs) {
    const CompdbPaths paths(req, root, stage, cache, wsRoot, !imageRootfs.empty());
    CompdbEntry e;
    e.directory = cwd;
    for (const auto& a : argv) e.arguments.push_back(paths.MapText(a));
    compdbToolchain(e, paths, tc, argv.empty() ? std::string() : argv[0], job.inputs.empty() ? std::string() : job.inputs[0].text, imageRootfs);
    if (!job.inputs.empty()) {
        const dsl::Value& in = job.inputs[0];
        std::string src;
        if (in.producer.empty()) {
            src = slash(root, in.text);
        } else if (const std::string* it = req.staged.Find(StagedKey(in.producer, in.text))) {
            src = paths.Map(normal(slash(slash(stage, "deps"), *it)));
        } else {
            src = paths.Map(normal(slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(in.producer))), in.text)));
        }
        e.file = src;
    }
    if (!job.outputs.empty()) e.output = paths.Map(normal(slash(slash(stage, "out"), job.outputs[0])));
    for (const auto& [at, from] : views) {
        auto hex = paths.ArtifactOf(from);
        auto placed = paths.Placed(at);
        if (hex && placed) e.placements.push_back(CompdbPlacement{CompdbPlacement::Kind::artifact, *placed, *hex, {}});
    }
    for (const auto& s : staged) {
        auto placed = paths.Placed(s.at);
        if (!placed) continue;
        CompdbPlacement p = s;
        p.at = *placed;
        e.placements.push_back(std::move(p));
    }
    // The files it reads that Jolt writes, such as a module mapper
    // (CXX-006), with their paths as the database names them.
    for (const auto& [name, lines] : job.files) {
        const std::string file = slash(slash(stage, "tmp"), name);
        auto placed = paths.Placed(file);
        auto text = readWhole(file);
        if (!placed || !text) continue;
        std::string t = jobDir.empty() ? *text : ReplacePrefixPaths(*text, jobDir, stage);
        e.placements.push_back(CompdbPlacement{CompdbPlacement::Kind::text, *placed, {}, paths.MapText(t)});
    }
    return e;
}

// What a task's perl reports of its Config in a job's sandbox (PERL-001
// rule 12): "=", its privlib and archlib; or "?" and the directories of
// its @INC if it can't load Config, which lies in archlib.
constexpr std::string_view perlConfigCheck =
    "if (eval { require Config; 1 }) { print \"=\\n$Config::Config{privlibexp}\\n$Config::Config{archlibexp}\\n\" } "
    "else { print join(\"\\n\", \"?\", grep { !ref } @INC), \"\\n\" }";

// Runs exe, a task's perl, in the job's sandbox spec, with its Config
// query; an error, after the task's name, if a core library directory isn't
// under artifact, where the job sees the toolchain artifact (PERL-001 rule
// 12).
std::optional<std::string> checkTaskPerl(sandbox::Spec spec, const std::string& exe, const std::string& artifact) {
    spec.argv = {exe, "-e", std::string(perlConfigCheck)};
    std::erase_if(spec.env, [](const auto& kv) { return kv.first == "PERL5LIB"; });
    sandbox::Result r = sandbox::Run(spec);
    if (r.error) return std::format("can't check its library directories in the job's sandbox: {}", *r.error);
    std::string out;
    for (const auto& p : r.parts) {
        if (!p.to_stderr) out += p.data;
    }
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < out.size();) {
        std::size_t nl = out.find('\n', at);
        if (nl == std::string::npos) nl = out.size();
        lines.push_back(out.substr(at, nl - at));
        at = nl + 1;
    }
    auto inside = [&](const std::string& d) {
        std::string c = filepath::Clean(d).str();
        return c == artifact || c.starts_with(artifact + "/");
    };
    if (r.exit_code != 0 || r.timed_out || lines.empty() || (lines[0] == "=" && lines.size() < 3) || (lines[0] != "=" && lines[0] != "?")) {
        std::string why = r.output;
        while (!why.empty() && (why.back() == '\n' || why.back() == ' ')) why.pop_back();
        return std::format("has a perl that doesn't report its library directories in the job's sandbox (exit code {}){}", r.exit_code,
                           why.empty() ? std::string() : ": " + why);
    }
    if (lines[0] == "?") {
        // Config.pm is in archlib, which the sandbox doesn't show.
        std::string outside;
        for (std::size_t k = 1; k < lines.size(); ++k) {
            if (!lines[k].empty() && !inside(lines[k])) outside += (outside.empty() ? "" : ", ") + lines[k];
        }
        return std::format("has a perl that can't load its Config in the job's sandbox: its library directories {} lie outside the toolchain "
                           "artifact, which the job sees at {}",
                           outside.empty() ? std::string("(none on @INC)") : outside, artifact);
    }
    for (std::size_t k : {1u, 2u}) {
        if (!inside(lines[k])) {
            return std::format("has a perl whose {} {} lies outside the toolchain artifact, which the job sees at {}", k == 1 ? "privlib" : "archlib",
                               lines[k], artifact);
        }
    }
    return std::nullopt;
}

}  // namespace

// jolt compdb (IDE-002 rule 7): a gcc or clang toolchain from a task
// reports its target and its system include directories as its compiles
// see them, in a sandboxed job of its own: its drivers never run outside
// one, as an image's don't (SANDBOX-008 rule 6).
std::variant<Executor::TaskToolchainReport, std::string> Executor::taskToolchainReport(
    const RunRequest& req, const Toolchain& t, const sandbox::Spec& spec, const std::vector<std::pair<std::string, std::string>>& env,
    const std::vector<const ExportedEnv*>& exported, const std::string& stage, const std::function<std::string(std::string)>& inJob,
    const std::function<std::string(const std::string&)>& fromJob) {
    const TaskToolchain& tt = *req.task_toolchain;
    // Its fingerprint: the toolchain's identity, which covers the
    // fingerprints of the jobs that produce its artifact and its drivers'
    // paths in it (IDENT-001 rule 11), and what the toolchain task exports
    // to its environment, with the fingerprints of the jobs whose outputs
    // ${root} shows.
    ident::Hasher h;
    ident::Encoder e(h);
    e.Field("jolt-toolchain-report");
    e.Int(1);
    e.String(tt.kind);
    e.Bytes(t.identity);
    e.List(exported.size());
    for (const auto* x : exported) {
        e.String(x->name);
        e.String(x->op);
        e.String(x->root);
        e.List(x->values.size());
        for (const auto& v : x->values) {
            e.List(v.segments.size());
            for (const auto& seg : v.segments) {
                e.Int(static_cast<int>(seg.kind));
                e.String(seg.text);
            }
        }
        e.List(x->root_files.size());
        for (const auto& f : x->root_files) {
            e.String(f.text);
            e.Bytes(req.producers.at(f.producer));
        }
    }
    const std::string fp = ident::Hex(h.Final());
    // Its artifact: a file of lines, a directory below the staging
    // directory relative to it ("s"), any other as it is ("a").
    constexpr std::string_view header = "jolt toolchain report 1";
    auto decode = [&](const std::string& text) -> std::optional<TaskToolchainReport> {
        TaskToolchainReport r;
        std::istringstream lines(text);
        std::string line;
        if (!std::getline(lines, line) || line != header) return std::nullopt;
        while (std::getline(lines, line)) {
            if (line.starts_with("target ")) {
                r.target = line.substr(7);
                continue;
            }
            const std::size_t sp = line.find(' ');
            if (sp == std::string::npos || line.size() < sp + 3 || line[sp + 2] != ' ') return std::nullopt;
            const std::string field = line.substr(0, sp), path = line.substr(sp + 3);
            const char where = line[sp + 1];
            if ((field != "c" && field != "c++") || (where != 's' && where != 'a')) return std::nullopt;
            (field == "c" ? r.c_include_dirs : r.cxx_include_dirs).push_back(where == 's' ? slash(stage, path) : path);
        }
        return r;
    };
    std::lock_guard lock(taskReportsMu_);
    auto discovery = work("toolchain.discover", std::format("{} in a job's sandbox", tt.task));
    if (cache_.Has(fp) && !cache_.Check(fp, "report")) {
        if (auto text = readWhole(slash(cache_.FilesDir(fp), "report"))) {
            if (auto r = decode(*text)) return *r;
        }
    }
    discovery->Did();
    auto failed = [&](std::string why) -> std::variant<TaskToolchainReport, std::string> {
        discovery->Fail();
        return why;
    };
    std::string text = std::string(header) + "\n";
    for (const bool c : {false, true}) {
        const std::string& driver = c ? t.spec.cc : t.spec.cxx;
        sandbox::Spec q = spec;
        q.argv = {inJob(driver), "-E", "-v", "-x", c ? "c" : "c++", "/dev/null", "-o", "/dev/null"};
        q.env = env;
        q.cwd = inJob(slash(stage, "tmp"));
        q.scratch = slash(slash(stage, "scratch"), c ? "report-c" : "report-c++");
        os::MkdirAll(q.scratch, 0777);
        q.timeout = std::chrono::seconds(60);
        q.on_output = {};
        sandbox::Result r = sandbox::Run(q);
        std::string cmd;
        for (const auto& a : q.argv) cmd += (cmd.empty() ? "" : " ") + a;
        if (r.error) return failed(std::format("{}: {}", cmd, *r.error));
        if (!r.violations.empty()) return failed(std::format("{}: {}", cmd, sandbox::ViolationsText(r.violations)));
        if (r.timed_out) return failed(std::format("{}: it didn't end within its time limit", cmd));
        if (r.exit_code != 0) return failed(std::format("{} exited with code {}: {}", cmd, r.exit_code, trimmed(r.output)));
        bool in = false;
        std::istringstream lines(r.output);
        for (std::string line; std::getline(lines, line);) {
            if (line.starts_with("Target: ") && !c) text += "target " + trimmed(line.substr(8)) + "\n";
            if (line.starts_with("#include <...> search starts here:")) {
                in = true;
            } else if (line.starts_with("End of search list.")) {
                in = false;
            } else if (in) {
                std::string dir = trimmed(line);
                while (!dir.empty() && dir.front() == ' ') dir.erase(0, 1);
                if (dir.ends_with(" (framework directory)")) dir.resize(dir.size() - 22);
                // As this machine has it: below the staging directory where
                // the job sees it at its fixed paths.
                const std::string p = normal(fromJob(normal(dir)));
                const std::string field = c ? "c" : "c++";
                if (p.starts_with(stage + "/")) text += field + " s " + p.substr(stage.size() + 1) + "\n";
                else text += field + " a " + p + "\n";
            }
        }
    }
    // Kept as a job's artifact is; one that can't be stored is only asked
    // again.
    const std::string dir = slash(stage, "report");
    os::MkdirAll(dir, 0777);
    writeText(slash(dir, "report"), text);
    (void)cache_.Store(fp, dir, {"report"}, "");
    auto r = decode(text);
    if (!r) return failed("its report can't be read");
    return *r;
}

std::variant<std::vector<std::string>, std::string> Executor::toolchainLibraryDirs(const std::string& key, const sandbox::Spec& spec,
                                                                                   const std::string& cxx, const std::string& sysroot,
                                                                                   const std::string& stage,
                                                                                   const std::function<std::string(std::string)>& inJob,
                                                                                   const std::function<std::string(const std::string&)>& fromJob) {
    auto staged = [&](const std::vector<std::pair<bool, std::string>>& dirs) {
        std::vector<std::string> out;
        for (const auto& [below, d] : dirs) out.push_back(below ? slash(stage, d) : d);
        return out;
    };
    std::lock_guard lock(libraryDirsMu_);
    if (auto it = libraryDirs_.find(key); it != libraryDirs_.end()) return staged(it->second);
    sandbox::Spec q = spec;
    q.argv = {inJob(cxx)};
    if (!sysroot.empty()) q.argv.push_back("--sysroot=" + inJob(sysroot));
    q.argv.push_back("-print-search-dirs");
    q.env = sandbox::JobEnvironment(parentPath(cxx), slash(stage, "home"), slash(stage, "tmp"));
    for (auto& kv : q.env) kv.second = inJob(kv.second);
    q.cwd = inJob(slash(stage, "tmp"));
    q.scratch = slash(slash(stage, "scratch"), "library-dirs");
    os::MkdirAll(q.scratch, 0777);
    q.timeout = std::chrono::seconds(60);
    q.on_output = {};
    sandbox::Result r = sandbox::Run(q);
    std::string cmd;
    for (const auto& a : q.argv) cmd += (cmd.empty() ? "" : " ") + a;
    if (r.error) return std::format("{}: {}", cmd, *r.error);
    if (!r.violations.empty()) return std::format("{}: {}", cmd, sandbox::ViolationsText(r.violations));
    if (r.timed_out) return std::format("{}: it didn't end within its time limit", cmd);
    if (r.exit_code != 0) return std::format("{} exited with code {}: {}", cmd, r.exit_code, trimmed(r.output));
    std::vector<std::pair<bool, std::string>> dirs;
    std::istringstream lines(r.output);
    for (std::string line; std::getline(lines, line);) {
        if (!line.starts_with("libraries:")) continue;
        std::string list = trimmed(line.substr(10));
        if (list.starts_with("=")) list.erase(0, 1);
        for (std::size_t k = 0; k <= list.size();) {
            std::size_t end = list.find(':', k);
            if (end == std::string::npos) end = list.size();
            std::string dir = list.substr(k, end - k);
            k = end + 1;
            if (dir.empty()) continue;
            // As this machine has it: below the staging directory where
            // the job sees it at its fixed paths.
            const std::string p = normal(fromJob(normal(dir)));
            std::pair<bool, std::string> d = p.starts_with(stage + "/") ? std::pair(true, p.substr(stage.size() + 1)) : std::pair(false, p);
            if (std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(std::move(d));
        }
    }
    libraryDirs_[key] = dirs;
    return staged(dirs);
}

// What a job that a for each over outputs("<dir>/<pattern>") created is
// fingerprinted by: the files of its creating job it reads, as inputs and
// arguments, count by their content, not by that job's fingerprint, so
// that a file that didn't change keeps the job's fingerprint when the
// creating job ran again (DSL-031 rule 5). The influences it is described
// by keep the creating job, whose artifact holds the files.
namespace {

const std::string keptFingerprintsName(const std::string& instance) { return std::string("fingerprints\0", 13) + instance; }

void putNumber(std::string& out, std::uint64_t v) {
    for (std::size_t i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
void putDigest(std::string& out, const ident::Digest& d) { out.append(reinterpret_cast<const char*>(d.data()), d.size()); }

struct KeptReader {
    std::string_view in;
    std::size_t at = 0;
    bool ok = true;
    std::uint64_t Number() {
        if (!ok || in.size() - at < 8) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[at + i])) << (8 * i);
        at += 8;
        return v;
    }
    ident::Digest Digest() {
        ident::Digest d{};
        if (!ok || in.size() - at < d.size()) {
            ok = false;
            return d;
        }
        std::memcpy(d.data(), in.data() + at, d.size());
        at += d.size();
        return d;
    }
    std::string String() {
        const std::uint64_t n = Number();
        if (!ok || in.size() - at < n) {
            ok = false;
            return {};
        }
        std::string s(in.substr(at, n));
        at += n;
        return s;
    }
};

}  // namespace

std::string KeptFingerprintsFile(const keep::Store& store, const std::string& instance) {
    return store.FileOf(keptFingerprintsName(instance), ident::Digest{});
}

std::optional<KeptFingerprints> ReadKeptFingerprints(const keep::Store& store, const std::string& instance) {
    auto bytes = store.Read(keptFingerprintsName(instance), ident::Digest{});
    if (!bytes) return std::nullopt;
    KeptReader r{*bytes};
    KeptFingerprints out;
    const std::uint64_t jobs = r.Number();
    for (std::uint64_t j = 0; r.ok && j < jobs; ++j) {
        std::string name = r.String();
        const std::uint64_t keys = r.Number();
        if (!r.ok || keys > MostKeptFingerprints) return std::nullopt;
        auto& of = out[std::move(name)];
        for (std::uint64_t k = 0; r.ok && k < keys; ++k) {
            const ident::Digest key = r.Digest();
            KeptFingerprint f;
            f.base = r.Digest();
            f.fingerprint = r.Digest();
            f.record = r.Digest();
            f.mark.ino = r.Number();
            f.mark.size = r.Number();
            of.emplace_back(key, f);
        }
    }
    if (!r.ok || r.at != bytes->size()) return std::nullopt;
    return out;
}

void WriteKeptFingerprints(const keep::Store& store, const std::string& instance, const KeptFingerprints& kept) {
    std::string out;
    putNumber(out, kept.size());
    for (const auto& [name, of] : kept) {
        putNumber(out, name.size());
        out += name;
        putNumber(out, of.size());
        for (const auto& [key, f] : of) {
            putDigest(out, key);
            putDigest(out, f.base);
            putDigest(out, f.fingerprint);
            putDigest(out, f.record);
            putNumber(out, f.mark.ino);
            putNumber(out, f.mark.size);
        }
    }
    store.Write(keptFingerprintsName(instance), ident::Digest{}, out);
}

namespace {

const std::string instanceFingerprintsName(const std::string& instance) { return std::string("instance fingerprints\0", 22) + instance; }

void putString(std::string& out, std::string_view s) {
    putNumber(out, s.size());
    out += s;
}
void putKept(std::string& out, const KeptFingerprint& f) {
    putDigest(out, f.base);
    putDigest(out, f.fingerprint);
    putDigest(out, f.record);
    putNumber(out, f.mark.ino);
    putNumber(out, f.mark.size);
}

// The answer of a read that identified a file, as a digest.
ident::Digest answerOf(const ident::FileId& f) {
    ident::Hasher h;
    ident::Encoder e(h);
    e.Field("file");
    e.String(f.path);
    e.Bytes(f.content);
    e.Bool(f.executable);
    e.Bool(f.link_target.has_value());
    if (f.link_target) e.String(*f.link_target);
    e.Bool(f.directory);
    return h.Final();
}
ident::Digest answerOf(const std::variant<ident::Digest, ident::StorePathFile>& id) {
    ident::Hasher h;
    ident::Encoder e(h);
    if (auto* d = std::get_if<ident::Digest>(&id)) {
        e.Field("content");
        e.Bytes(*d);
    } else {
        const auto& sp = std::get<ident::StorePathFile>(id);
        e.Field("store path");
        e.String(sp.store_path);
        e.String(sp.path);
    }
    return h.Final();
}

}  // namespace

std::string InstanceFingerprintsFile(const keep::Store& store, const std::string& instance) {
    return store.FileOf(instanceFingerprintsName(instance), ident::Digest{});
}

std::optional<std::vector<InstanceFingerprints>> ReadInstanceFingerprints(const keep::Store& store, const std::string& instance) {
    auto bytes = store.Read(instanceFingerprintsName(instance), ident::Digest{});
    if (!bytes) return std::nullopt;
    KeptReader r{*bytes};
    std::vector<InstanceFingerprints> out;
    const std::uint64_t records = r.Number();
    if (!r.ok || records > MostInstanceFingerprints) return std::nullopt;
    for (std::uint64_t k = 0; r.ok && k < records; ++k) {
        InstanceFingerprints f;
        f.evaluation = r.Digest();
        const std::uint64_t reads = r.Number();
        for (std::uint64_t i = 0; r.ok && i < reads; ++i) {
            KeptRead read;
            const std::uint64_t kind = r.Number();
            if (kind > static_cast<std::uint64_t>(KeptRead::Kind::producer)) return std::nullopt;
            read.kind = static_cast<KeptRead::Kind>(kind);
            read.what = r.String();
            read.answer = r.Digest();
            f.reads.push_back(std::move(read));
        }
        const std::uint64_t jobs = r.Number();
        for (std::uint64_t i = 0; r.ok && i < jobs; ++i) {
            InstanceJobFingerprint j;
            j.id = r.String();
            j.name = r.String();
            j.fingerprint = r.Digest();
            const std::uint64_t has = r.Number();
            if (has > 3) return std::nullopt;
            if (has & 1) j.candidates = r.Digest();
            if (has & 2) {
                KeptFingerprint kf;
                kf.base = r.Digest();
                kf.fingerprint = r.Digest();
                kf.record = r.Digest();
                kf.mark.ino = r.Number();
                kf.mark.size = r.Number();
                j.record = kf;
            }
            f.jobs.push_back(std::move(j));
        }
        out.push_back(std::move(f));
    }
    if (!r.ok || r.at != bytes->size()) return std::nullopt;
    return out;
}

void WriteInstanceFingerprints(const keep::Store& store, const std::string& instance, const std::vector<InstanceFingerprints>& kept) {
    std::string out;
    const std::size_t records = std::min(kept.size(), MostInstanceFingerprints);
    putNumber(out, records);
    for (std::size_t k = 0; k < records; ++k) {
        const InstanceFingerprints& f = kept[k];
        putDigest(out, f.evaluation);
        putNumber(out, f.reads.size());
        for (const auto& read : f.reads) {
            putNumber(out, static_cast<std::uint64_t>(read.kind));
            putString(out, read.what);
            putDigest(out, read.answer);
        }
        putNumber(out, f.jobs.size());
        for (const auto& j : f.jobs) {
            putString(out, j.id);
            putString(out, j.name);
            putDigest(out, j.fingerprint);
            putNumber(out, (j.candidates ? 1 : 0) | (j.record ? 2 : 0));
            if (j.candidates) putDigest(out, *j.candidates);
            if (j.record) putKept(out, *j.record);
        }
    }
    store.Write(instanceFingerprintsName(instance), ident::Digest{}, out);
}

ident::Digest ListsRecord(const InstanceFingerprints& record) {
    ident::Hasher h;
    ident::Encoder e(h);
    e.Bytes(record.evaluation);
    e.List(record.reads.size());
    for (const auto& read : record.reads) {
        e.Int(static_cast<std::int64_t>(read.kind));
        e.String(read.what);
        e.Bytes(read.answer);
    }
    e.List(record.jobs.size());
    for (const auto& j : record.jobs) {
        e.String(j.id);
        e.Bool(j.candidates.has_value());
        if (j.candidates) e.Bytes(*j.candidates);
    }
    return h.Final();
}

namespace {
const std::string verifiedListsName("candidate lists\0", 16);
}

std::string VerifiedListsFile(const keep::Store& store) { return store.FileOf(verifiedListsName, ident::Digest{}); }

std::optional<VerifiedLists> ReadVerifiedLists(const keep::Store& store) {
    auto bytes = store.Read(verifiedListsName, ident::Digest{});
    if (!bytes) return std::nullopt;
    KeptReader r{*bytes};
    VerifiedLists out;
    const std::uint64_t dirs = r.Number();
    for (std::uint64_t k = 0; r.ok && k < dirs; ++k) out.dirs.push_back(r.String());
    const std::uint64_t records = r.Number();
    for (std::uint64_t k = 0; r.ok && k < records; ++k) {
        std::string instance = r.String();
        VerifiedLists::Record record;
        record.record = r.Digest();
        const std::uint64_t in = r.Number();
        for (std::uint64_t d = 0; r.ok && d < in; ++d) {
            const std::uint64_t dir = r.Number();
            if (dir >= out.dirs.size()) r.ok = false;
            record.dirs.push_back(static_cast<std::uint32_t>(dir));
        }
        record.content = r.Digest();
        const std::uint64_t producers = r.Number();
        for (std::uint64_t p = 0; r.ok && p < producers; ++p) {
            const ident::Digest fp = r.Digest();
            record.producers.emplace_back(fp, r.Digest());
        }
        out.records.insert_or_assign(std::move(instance), std::move(record));
    }
    if (!r.ok || r.at != bytes->size()) return std::nullopt;
    return out;
}

void WriteVerifiedLists(const keep::Store& store, const VerifiedLists& lists) {
    std::string out;
    putNumber(out, lists.dirs.size());
    for (const auto& dir : lists.dirs) putString(out, dir);
    putNumber(out, lists.records.size());
    for (const auto& [instance, record] : lists.records) {
        putString(out, instance);
        putDigest(out, record.record);
        putNumber(out, record.dirs.size());
        for (std::uint32_t dir : record.dirs) putNumber(out, dir);
        putDigest(out, record.content);
        putNumber(out, record.producers.size());
        for (const auto& [fp, content] : record.producers) {
            putDigest(out, fp);
            putDigest(out, content);
        }
    }
    store.Write(verifiedListsName, ident::Digest{}, out);
}

std::optional<std::string> Executor::ReadsChanged(const std::vector<KeptRead>& reads, const dsl::Config& c) {
    std::optional<Toolchain> t;
    auto machine = [&]() -> const Toolchain* {
        if (!t) {
            auto tc = toolchain(c, false);
            if (!std::holds_alternative<Toolchain>(tc)) return nullptr;
            t = std::get<Toolchain>(std::move(tc));
        }
        return &*t;
    };
    const dsl::Toolchain* named = c.CxxToolchain();
    for (const KeptRead& r : reads) {
        switch (r.kind) {
        case KeptRead::Kind::toolchain: {
            const Toolchain* now = r.what == c.name ? machine() : nullptr;
            if (!now || now->identity != r.answer) return std::format("the toolchain \"{}\" changed", named ? named->name : c.name);
            break;
        }
        case KeptRead::Kind::syslib: {
            const Toolchain* now = machine();
            std::optional<std::string> file = now ? syslibFile(*now, r.what) : std::nullopt;
            auto id = file ? identify(*file) : std::nullopt;
            if (!id || answerOf(*id) != r.answer) return std::format("the system library {} changed", r.what);
            break;
        }
        case KeptRead::Kind::file: {
            auto id = ident::IdentifyFile(root_, r.what, &index_);
            auto* f = std::get_if<ident::FileId>(&id);
            if (!f || answerOf(*f) != r.answer) return std::format("the file {} changed", r.what);
            break;
        }
        default: break;
        }
    }
    return std::nullopt;
}

std::optional<ident::Digest> Executor::CandidatesContent(const dsl::DeclaredJob& job, const std::map<std::string, ident::Digest>& producers,
                                                         CandidateDirs* dirs) {
    // As run's compile finds its candidates, without relocation.
    if (job.inputs.size() < 2) {
        if (dirs) dirs->in_snapshot = false;
        return std::nullopt;
    }
    const dsl::CowVector<dsl::Value>& shared = job.inputs.Tail();
    if (!shared.empty() && job.inputs.size() - shared.size() == 1) return candidateContent(shared, root_, &producers, dirs);
    if (shared.empty()) return candidateContent(job.inputs.Head().subspan(1), root_, &producers, dirs);
    return candidateContent(dsl::CowVector<dsl::Value>(joinedCandidates(job.inputs.Head().subspan(1), shared.Share())), root_, &producers, dirs);
}

std::uint32_t Executor::candidateDir(std::string_view dir) {
    std::lock_guard lock(candidateDirsMu_);
    std::string key(dir);
    if (auto it = candidateDirIds_.find(key); it != candidateDirIds_.end()) return it->second;
    const std::uint32_t id = static_cast<std::uint32_t>(candidateDirs_.size());
    candidateDirs_.push_back(key);
    candidateDirIds_.emplace(std::move(key), id);
    return id;
}

std::string Executor::CandidateDirectory(std::uint32_t id) {
    std::lock_guard lock(candidateDirsMu_);
    return candidateDirs_.at(id);
}

std::optional<ident::Digest> Executor::DirectoryNow(const std::string& dir) {
    const ident::Digest tree = index_.Tree();  // waits for the snapshot
    if (!index_.Listable()) return std::nullopt;
    if (dir.empty()) return tree;
    auto entry = index_.Find(dir);
    if (!entry || entry->type != ident::IndexType::directory) return std::nullopt;
    return entry->digest;
}

ident::Digest DirectoriesContent(std::span<const std::pair<std::string_view, ident::Digest>> dirs) {
    ident::Hasher h;
    ident::Encoder e(h);
    e.List(dirs.size());
    for (const auto& [path, digest] : dirs) {
        e.String(path);
        e.Bytes(digest);
    }
    return h.Final();
}

std::optional<KeptFingerprint> Executor::KeptRecordOf(const std::string& instance, const std::string& job, const ident::Digest& fingerprint) {
    if (!keptFps_) return std::nullopt;
    auto g = keptGroup(instance);
    std::lock_guard lock(g->mu);
    auto j = g->jobs.find(job);
    if (j == g->jobs.end()) return std::nullopt;
    for (const auto& [key, f] : j->second) {
        if (f.fingerprint == fingerprint) return f;
    }
    return std::nullopt;
}

void Executor::UseInstanceFingerprints(const InstanceFingerprints& kept) {
    // Now, by the task instance's own job, beside those of the others: at
    // the end of the build they would all wait for the file system
    // together. The artifacts are marked by who found them in the cache.
    for (const auto& j : kept.jobs) {
        if (!j.record || j.record->base == ident::Digest{}) continue;  // not a compile's
        const std::string base = ident::Hex(j.record->base);
        // Of its file if its record is still first there, or else moved
        // first.
        if (cache_.UseIncludeRecords(base, j.record->mark)) continue;
        for (const auto& rec : cache_.IncludeRecords(base)) {
            auto sorted = rec;
            std::sort(sorted.begin(), sorted.end(), [](const ident::ReadHeader& a, const ident::ReadHeader& b) { return a.path < b.path; });
            if (cache::IncludeRecordId(sorted) != j.record->record) continue;
            cache_.MatchedIncludeRecord(base, rec);
            break;
        }
    }
}

std::shared_ptr<Executor::KeptGroup> Executor::keptGroup(const std::string& instance) {
    std::shared_ptr<KeptGroup> g;
    {
        std::lock_guard lock(keptGroupsMu_);
        auto& e = keptGroups_[instance];
        if (!e) {
            e = std::make_shared<KeptGroup>();
            e->instance = instance;
        }
        g = e;
    }
    std::lock_guard lock(g->mu);
    if (!g->loaded) {
        g->loaded = true;
        if (auto read = ReadKeptFingerprints(*keptFps_, instance)) g->jobs = std::move(*read);
    }
    return g;
}

void Executor::FinishKeptFingerprints() {
    if (!keptFps_) return;
    std::vector<KeptUse> uses;
    std::vector<std::shared_ptr<KeptGroup>> groups;
    {
        std::lock_guard lock(keptGroupsMu_);
        uses.swap(keptUses_);
        for (const auto& [name, g] : keptGroups_) groups.push_back(g);
    }
    // Each use is a few waits for the file system: many at once.
    std::atomic<std::size_t> next{0};
    gopp::sync::WaitGroup done;
    const std::size_t workers = std::min<std::size_t>(uses.size(), 64);
    for (std::size_t w = 0; w < workers; ++w) {
        done.Add(1);
        gopp::go([&] {
            for (std::size_t k = next.fetch_add(1); k < uses.size(); k = next.fetch_add(1)) {
                KeptUse& u = uses[k];
                (void)cache_.Has(ident::Hex(u.kept.fingerprint));
                if (u.kept.base == ident::Digest{}) continue;  // not a compile's
                const std::string base = ident::Hex(u.kept.base);
                // Of its file if its record is still first there, or else
                // moved first.
                if (cache_.UseIncludeRecords(base, u.kept.mark)) continue;
                for (const auto& rec : cache_.IncludeRecords(base)) {
                    auto sorted = rec;
                    std::sort(sorted.begin(), sorted.end(), [](const ident::ReadHeader& a, const ident::ReadHeader& b) { return a.path < b.path; });
                    if (cache::IncludeRecordId(sorted) != u.kept.record) continue;
                    cache_.MatchedIncludeRecord(base, rec);
                    if (auto mark = cache_.IncludeRecordsMark(base)) {
                        std::lock_guard lock(u.group->mu);
                        if (auto j = u.group->jobs.find(u.job); j != u.group->jobs.end()) {
                            for (auto& [key, f] : j->second) {
                                if (key != u.key || f.fingerprint != u.kept.fingerprint) continue;
                                f.mark = *mark;
                                u.group->dirty = true;
                            }
                        }
                    }
                    break;
                }
            }
            done.Done();
        });
    }
    done.Wait();
    for (const auto& g : groups) {
        std::lock_guard lock(g->mu);
        if (!g->dirty) continue;
        g->dirty = false;
        WriteKeptFingerprints(*keptFps_, g->instance, g->jobs);
    }
}

static ident::JobInfluences createdByContent(const ident::JobInfluences& inf, const std::string& createdBy,
                                             const std::optional<std::map<std::string, cache::FileEntry>>& files, const RunRequest& req) {
    if (createdBy.empty() || !files) return inf;
    auto p = req.producers.find(createdBy);
    if (p == req.producers.end()) return inf;
    const ident::Digest creating = p->second;
    auto content = [&](const std::string& text) -> std::optional<ident::Digest> {
        auto it = files->find(text);
        if (it == files->end() || it->second.IsDirectory()) return std::nullopt;
        const cache::FileEntry& f = it->second;
        return ident::HashBytes(std::format("created file\n{}\n{}\n{}", ident::Hex(f.hash), f.executable ? "x" : "-", f.link_target));
    };
    ident::JobInfluences out = inf;
    for (auto& g : out.generated) {
        if (g.producer != creating) continue;
        if (auto c = content(g.path)) g.producer = *c;
    }
    for (auto& a : out.run) {
        for (auto& part : a) {
            if (part.kind != ident::ArgPart::Kind::generated || part.producer != creating) continue;
            if (auto c = content(part.text)) part.producer = *c;
        }
    }
    return out;
}

RunResult Executor::run(const RunRequest& req, const std::string& root) {
    if (req.job && req.job->kind == "http") return runHttp(req);
    if (req.job && req.job->kind == "perl.fetch") return runPerlFetch(req);  // PERL-001
    if (req.job && req.job->kind == "dotnet.packages") return runDotnetPackages(req);  // DOTNET-001
    if (req.job && req.job->kind == "java.artifacts") return runJavaArtifacts(req);  // JAVA-001
    if (req.job && req.job->kind == "patch") return runPatch(req, root);  // PATCH-001
    if (req.job && req.job->kind == "tree") return runTree(req, root);  // FILES-001
    if (req.job && req.job->kind == dsl::LayoutKind) return runLayout(req, root);  // DSL-037
    if (req.job && req.job->kind == cmake::tmpl::Kind) return runCMakeTemplate(req, root);  // CMAKE-004
    if (req.job && req.job->kind == cxx::config::Kind) return runCxxConfig(req, root);  // CXX-020
    if (req.job && req.job->kind == "archive") return runArchive(req, root);  // FILES-002
    if (req.job && (req.job->kind == "cxx.embed" || req.job->kind == "cxx.embed_header")) return runEmbed(req, root);  // CXX-014
    if (req.job && req.job->kind == "git") return runGit(req);  // DOWNLOAD-002
    if (req.job && req.job->kind == "go.modules") return runGoModules(req, root);  // GO-003
    if (req.job && req.job->kind == "rust.crates") return runRustCrates(req, root);  // RUST-003
    if (req.job && req.job->kind == "npm.packages") return runNpmPackages(req, root);  // NODE-001
    if (req.job && req.job->kind == "ninja.import") return runNinjaImport(req, root);  // NINJA-001
    if (req.job && cmake::native::IsImport(req.job->kind)) return runImport(req);
    if (req.job && (req.job->kind == "googletest.report" || req.job->kind == "go.report" || req.job->kind == "rust.report" || req.job->kind == "pytest.report" || req.job->kind == "java.report" || req.job->kind == "npm.report" || req.job->kind == "lint.report" || cmake::testrun::IsReport(req.job->kind))) return runReport(req);  // CXX-008, GO-002, RUST-002, PYTHON-002, CMAKE-003, MESON-003, NODE-003, LINT-001
    if (req.job && req.job->kind == "coverage.report") return runCoverageReport(req, root);  // COVERAGE-001
    if (req.job && req.job->kind == "oci.pull") return runOciPull(req);  // DOCKER-002
    if (req.job && req.job->kind == "oci.push") return runOciPush(req);  // DOCKER-003
    if (req.job && publish::IsRelease(req.job->kind)) return runGithubRelease(req, root);  // PUBLISH-001
    if (req.job && publish::IsPrimitive(req.job->kind)) return runHttpPut(req, root);  // PUBLISH-001
    if (req.job && req.job->kind == "sbom.license") return runSbomLicense(req, root);  // SBOM-001
    if (req.job && req.job->kind == "sbom") return runSbom(req);                       // SBOM-001
    if (req.job && k8s::RunsNoCommand(req.job->kind)) return runK8s(req, root);  // K8S-001, K8S-004 to K8S-006
    if (req.job && req.job->kind == "oci.build") return runOciBuild(req, root);  // DOCKER-001
    if (req.job && req.job->kind == "oci.run") return runOciRun(req, root);  // DOCKER-004
    // A job that is to execute its commands takes its turn first: thousands
    // of them are ready at once in a build with little cached, and each
    // that has worked out its fingerprint and its sandbox holds those, and
    // the stack that did it, until it has its CPUs. One that is only
    // looked up, shown, described or listed for jolt compdb waits for no
    // turn.
    JobTurns::Turn turn;
    if (req.job && !req.lookup_only && !req.inspect && !req.describe && !req.compdb && !req.version) {
        auto got = turns_.Take([&] { return (req.cancel && req.cancel->Stopped()) || (req.abandon && req.abandon()); });
        if (!got) {
            // Cancelled while it waited (ENGINE-003 rule 14).
            RunResult res;
            res.cancelled = true;
            return res;
        }
        turn = std::move(*got);
    }
    return runCommands(req, root, turn);
}

[[gnu::noinline]] RunResult Executor::runCommands(const RunRequest& req, const std::string& root, JobTurns::Turn& turn) {
    // A zig job with cc in a configuration that names a C/C++ toolchain
    // builds for the abi of that toolchain's target (ZIG-001 rule 5), put
    // in its command before its fingerprint is computed, so that the
    // fingerprint and a worker's command have it. In an image, that of the
    // image's C/C++ toolchain (ZIG-001 rule 12, SANDBOX-008), once the
    // image is there; until then, the job's root below says why it can't
    // run yet.
    if (req.job && zig::IsPrimitive(req.job->kind)) {
        auto abi = [](const dsl::Value& a) {
            return std::any_of(a.segments.begin(), a.segments.end(), [](const dsl::Segment& s) {
                return s.kind == dsl::Segment::Kind::placeholder && s.text == zig::AbiPlaceholder;
            });
        };
        std::shared_ptr<const Root> image;
        bool known = true;
        const dsl::ValuesView runArgs(req.job->run);  // not made for it, if it is in runs
        if (req.root && std::any_of(runArgs.begin(), runArgs.end(), abi)) {
            auto r = rootOf(req);
            if (auto* i = std::get_if<std::shared_ptr<const Root>>(&r)) image = *i;
            else known = false;
        }
        if (known && std::any_of(runArgs.begin(), runArgs.end(), abi)) {
            std::string env;
            if (image) {
                auto tc = rootToolchain(*req.config, *image, req.root_toolchain ? &*req.root_toolchain : nullptr);
                if (auto* e = std::get_if<std::string>(&tc)) {
                    RunResult failed;
                    failed.error = std::format("{}: {}", req.name, *e);
                    return failed;
                }
                env = ident::TripleEnvironment(std::get<Toolchain>(tc).spec.target);
            } else if (!req.task_toolchain) {
                auto tc = toolchain(*req.config, req.own_toolchain);
                if (auto* e = std::get_if<std::string>(&tc)) {
                    RunResult failed;
                    failed.error = remoteToolchain_ && !req.own_toolchain ? std::format("{}: {}", req.name, *e) : *e;
                    return failed;
                }
                env = ident::TripleEnvironment(std::get<Toolchain>(tc).spec.target);
            }
            dsl::DeclaredJob withAbi = *req.job;
            for (auto& a : withAbi.run.Mut()) {
                if (!abi(a)) continue;
                std::string text;
                for (const auto& s : a.segments) {
                    if (s.kind == dsl::Segment::Kind::placeholder) text += env.empty() ? std::string() : "-" + env;
                    else text += s.text;
                }
                a = dsl::Value::String(text);
            }
            RunRequest r = req;
            r.job = &withAbi;
            return runCommands(r, root, turn);
        }
    }
    // A test job of rule.cmake.test or rule.meson.test reads the files below
    // the workspace directories among its inputs: all of srcdir, or the
    // directories of test_data (CMAKE-003 rule 7, MESON-003 rule 7).
    if (req.job && (cmake::testrun::IsTest(req.job->kind) || cmake::testrun::IsAll(req.job->kind)) && !req.job->fields.contains("jolt_expanded")) {
        dsl::DeclaredJob x = *req.job;
        std::vector<dsl::Value> inputs;
        std::set<std::string> seen;
        for (const auto& in : x.inputs) {
            const std::string dir = in.text.empty() || in.text == "." ? root : slash(root, in.text);
            if (!in.producer.empty() || !isDirectory(dir)) {
                if (in.producer.empty() && !seen.insert(in.text).second) continue;
                inputs.push_back(in);
                continue;
            }
            std::vector<std::string> files;
            filepath::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
                if (err) return filepath::SkipAll;
                if (p == dir) return nullptr;
                if (d->IsDir() && (d->Name() == ".jolt" || d->Name() == ".git")) return filepath::SkipDir;
                if (d->Type().IsRegular()) files.push_back(relativeTo(std::string(p), dir));
                return nullptr;
            });
            std::sort(files.begin(), files.end());
            for (const auto& f : files) {
                std::string t = in.text.empty() || in.text == "." ? f : slash(in.text, f);
                if (seen.insert(t).second) inputs.push_back(dsl::Value::Path(t));
            }
        }
        x.inputs = dsl::ValueList(std::move(inputs));
        x.fields["jolt_expanded"] = dsl::Value::Bool(true);
        RunRequest r = req;
        r.job = &x;
        return runCommands(r, root, turn);
    }
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    // What its fingerprint reads of the machine is noted (IDENT-005 rule
    // 2), and what rule 2 doesn't name is said (rule 7): the reads of a
    // job in an included workspace or in an image, of a job that another
    // created, and of one that uses a tool.
    ReadTrace* const trace = req.trace;
    if (trace) {
        if (job.kind != "cxx.compile" && job.kind != "cxx.archive" && job.kind != "cxx.link") trace->Unsupported("a job of the kind " + job.kind);
        if (!req.workspace.empty()) trace->Unsupported("a job of an included workspace");
        if (req.root) trace->Unsupported("an image");
        if (!req.tools.empty() || req.dotnet_config) trace->Unsupported("a tool");
        if (!job.hosts.empty()) trace->Unsupported("a host program");
        if (!job.system_programs.empty()) trace->Unsupported("a system program");
    }
    // Staging: from here until its CPUs are asked for, and from when it has
    // them until its command starts (ENGINE-005), named if it takes a while,
    // and its time on its line at the verbose level (ENGINE-006).
    const auto stagingStarted = std::chrono::steady_clock::now();
    // Reported as a job of its own, stage <job>, paused while the job
    // waits for its CPUs; failed if the job fails before its command
    // starts, with the job's error (ENGINE-006 rule 23).
    std::shared_ptr<Work> staging;
    // Not for jolt compdb, which stages a compile only to name its files
    // (IDE-002).
    if (!req.lookup_only && !req.inspect && !req.compdb) staging = work("stage", req.name);
    struct StageEnd {
        std::shared_ptr<Work>& w;
        const RunResult& res;
        ~StageEnd() {
            if (w && res.cancelled) w->Cancel();  // ENGINE-003 rule 14
            else if (w && res.error) w->Fail();
        }
    } stageEnd{staging, res};
    // The jobs of rule.cmake's and rule.meson's native modes (CMAKE-002,
    // MESON-002): their source and build directories are at fixed paths, and
    // an edge job is fingerprinted by its command and the contents of what
    // it reads, or as a compile if its edge has a depfile.
    const bool edge = cmake::native::IsEdge(job.kind);
    const bool native = cmake::native::IsNative(job.kind);
    // rule.cmake.test's and rule.meson.test's jobs (CMAKE-003, MESON-003).
    const bool testList = cmake::testrun::IsList(job.kind);
    const bool testJob = cmake::testrun::IsTest(job.kind);
    const bool testAll = cmake::testrun::IsAll(job.kind);
    // rule.ninja's jobs (NINJA-001): their build directory holds their
    // source files, and they have no configure job.
    const bool ninjaJob = ninja::IsCreated(job.kind);
    auto field = [&](const char* name) -> const dsl::Value* {
        auto it = job.fields.find(name);
        if (it == job.fields.end()) return nullptr;
        if (it->second.kind == dsl::Value::Kind::list) return it->second.items.empty() ? nullptr : &it->second.items.front();
        return &it->second;
    };
    const dsl::Value* srcdir = native ? field("srcdir") : nullptr;
    const dsl::Value* configured = native ? field("configured") : nullptr;
    // Where a rule.ninja job sees its build directory (NINJA-001).
    const std::string ninjaBuild = ninjaJob && srcdir ? ninja::JobBuildDir(*srcdir) : std::string();
    // A rule.ninja compile's: the directory tree the build file's relative
    // paths reach, whose files are its candidate headers (NINJA-001 rule 9).
    const dsl::Value* ninjaTree = ninjaJob ? field("tree") : nullptr;
    const std::string depfile = edge && field("depfile") ? field("depfile")->Plain() : std::string();
    const std::string description = edge && field("description") ? field("description")->Plain() : std::string();
    // A rule.ninja edge with deps = msvc, whose compiler's /showIncludes
    // output names the headers it read (NINJA-001 rule 9), counts as a
    // compile as one with a depfile does.
    const bool msvcDepsEdge = ninjaJob && field("deps") && field("deps")->Plain() == "msvc";
    const std::string msvcDepsPrefix = msvcDepsEdge && field("msvc_deps_prefix") ? field("msvc_deps_prefix")->Plain() : std::string("Note: including file:");
    const bool depfileEdge = !depfile.empty() || msvcDepsEdge;
    // A go.build, go.test or go.list job runs the configuration's go
    // toolchain (GO-001, GO-002), and its C/C++ toolchain only with cgo.
    const bool goJob = golang::RunsGo(job.kind);
    const bool cgo = golang::UsesCgo(job);
    const bool rustJob = rust::RunsCargo(job.kind);
    // A job that runs the configuration's python toolchain: python.wheels,
    // python.venv, pytest's jobs, and a python job in a configuration that
    // names one (PYTHON-001 rule 9, PYTHON-002 rule 3).
    // The job's arguments, read where the list holds them: those of a
    // task's compiles are lists in runs that share what they begin with
    // (DSL-008), which reading one as a vector would copy for the job.
    const dsl::ValuesView runArgs(job.run);
    const bool pyJob = std::any_of(runArgs.begin(), runArgs.end(), [](const dsl::Value& a) {
        return std::any_of(a.segments.begin(), a.segments.end(), [](const dsl::Segment& s) {
            return s.kind == dsl::Segment::Kind::placeholder && s.text == python::InterpreterPlaceholder;
        });
    });
    // A job that uses the perl toolchain: its command holds
    // ${toolchain.perl} (PERL-001 rule 10), as the perl.lib job's and
    // rule.autotools's configure job's when it runs autoreconf do.
    auto perlIn = [](const dsl::Value& a) {
        return std::any_of(a.segments.begin(), a.segments.end(), [](const dsl::Segment& s) {
            return s.kind == dsl::Segment::Kind::placeholder && s.text == perl::InterpreterPlaceholder;
        });
    };
    const bool plJob = std::any_of(runArgs.begin(), runArgs.end(), perlIn) || std::any_of(job.files.begin(), job.files.end(), [&](const auto& f) {
                           return std::any_of(f.second.begin(), f.second.end(), perlIn);
                       });
    // In a configuration with a root, the image the job runs in, whose
    // toolchain, host programs and system libraries it uses (SANDBOX-008).
    std::shared_ptr<const Root> image;
    if (req.root) {
        auto r = rootOf(req);
        if (auto* e = std::get_if<std::string>(&r)) {
            res.error = *e;
            return res;
        }
        if (std::holds_alternative<std::monostate>(r)) {
            // Its image's job hasn't run yet: known once it has.
            if (req.lookup_only) {
                res.unknown = true;
                return res;
            }
            res.error = std::format("{}: the image of its root task \"{}\" isn't in the local cache", req.name, req.root->task);
            return res;
        }
        image = std::get<std::shared_ptr<const Root>>(r);
    }
    // Inside an image, its go and rust toolchains are the image's
    // (SANDBOX-008).
    std::optional<ident::GoToolchain> gt;
    if (goJob) {
        auto g = image ? rootGoToolchain(*req.config, *image) : goToolchain(*req.config, req.own_toolchain);
        if (auto* e = std::get_if<std::string>(&g)) {
            res.error = *e;
            return res;
        }
        gt = std::get<ident::GoToolchain>(g);
    }
    // A rust.build, rust.test or rust.list job runs the configuration's
    // rust toolchain for its target (RUST-001, RUST-002), and links with its
    // C/C++ toolchain, if it names one; on a worker, inside an image, if the
    // client found one there (JobDescription.root_toolchain).
    const bool rustCxx = rustJob && (image && req.root_toolchain_given ? req.root_toolchain.has_value() : req.config->CxxToolchain() != nullptr);
    std::optional<ident::RustToolchain> rt;
    std::string rustTarget;
    if (rustJob) {
        auto r = image ? rootRustToolchain(*req.config, *image) : rustToolchain(*req.config, req.own_toolchain);
        if (auto* e = std::get_if<std::string>(&r)) {
            res.error = *e;
            return res;
        }
        rt = std::get<ident::RustToolchain>(r);
        for (const auto& a : runArgs) {
            if (a.IsPlainString() && a.Plain().starts_with("--target=")) rustTarget = a.Plain().substr(9);
        }
    }
    // A rust.test or rust.list job of a coverage configuration: the rust
    // toolchain's llvm-tools, llvm-profdata and llvm-cov in
    // lib/rustlib/<host triple>/bin of its sysroot, which its identity
    // covers with the sysroot (COVERAGE-001 rule 6, RUST-001 rule 1).
    std::string rustProfdata, rustLlvmCov;
    if (rt && job.fields.contains("coverage") && job.fields.at("coverage").b) {
        auto err = RustCoverageTools(*rt, image ? &image->fs : nullptr, req.config->RustToolchain() ? req.config->RustToolchain()->name : std::string("rust"),
                                     rustProfdata, rustLlvmCov);
        if (!err.empty()) {
            res.error = std::format("{}: {}", req.name, err);
            return res;
        }
    }
    // A rust job that cross-compiles, whose target isn't rustc's host
    // triple: its build scripts and procedural macros, host code, are
    // linked with the C/C++ toolchain of the builtin configuration host
    // for the job's execution platform (RUST-001 rule 8, DIST-001). Inside
    // an image, the image's toolchain links the program and cc on the
    // image's PATH its build scripts (RUST-001 rule 8, SANDBOX-008).
    std::optional<Toolchain> hostLinker;
    if (rt && !image && !rt->host.empty() && !rustTarget.empty() && rt->host != rustTarget) {
        std::variant<const dsl::Config*, std::string> hc =
            hostConfig_ ? hostConfig_(req.config->exec_os, req.config->exec_arch)
                        : std::variant<const dsl::Config*, std::string>(std::string("there is no builtin configuration host"));
        std::variant<Toolchain, std::string> ht = std::holds_alternative<std::string>(hc) ? std::variant<Toolchain, std::string>(std::get<std::string>(hc))
                                                                                          : toolchain(*std::get<const dsl::Config*>(hc), req.own_toolchain);
        if (auto* e = std::get_if<std::string>(&ht)) {
            res.error = std::format("{}: it cross-compiles for {} on {}, so the C/C++ toolchain of the configuration host links its build scripts: {}",
                                    req.name, rustTarget, rt->host, *e);
            return res;
        }
        hostLinker = std::get<Toolchain>(std::move(ht));
        // It must build for rustc's host triple: its target, as its driver
        // reports it, or with --remote as the workers of the job's
        // execution platform report it (RUST-001 rule 8, DIST-001).
        if (!ident::TriplesMatch(hostLinker->spec.target, rt->host)) {
            const dsl::Toolchain* named = std::get<const dsl::Config*>(hc)->CxxToolchain();
            res.error = std::format("{}: it cross-compiles for {} on rustc's host triple {}, so the C/C++ toolchain \"{}\" of the configuration host "
                                    "links its build scripts and procedural macros, but that toolchain targets {}, not {}; name a C/C++ toolchain "
                                    "for {} with host_toolchain in jolt.workspace (DSL-011)",
                                    req.name, rustTarget, rt->host, named ? named->name : hostLinker->spec.kind,
                                    hostLinker->spec.target.empty() ? std::string("no known triple") : hostLinker->spec.target, rt->host, rt->host);
            return res;
        }
    }
    // A python job's interpreter (PYTHON-001): the machine's, or a task's
    // (rule 10), whose identity is its kind and the fingerprint of the job
    // that produces it.
    std::optional<ident::PythonToolchain> pt;
    bool pyTask = false;  // a task provides the interpreter (rule 10)
    if (pyJob) {
        if (image) {
            res.error = std::format("{}: python jobs in a configuration with an image root run the image's python3", req.name);
            return res;
        }
        if (auto it = job.fields.find(python::TaskInterpreterField); it != job.fields.end() && !it->second.producer.empty()) {
            ident::PythonToolchain p;
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("python-toolchain-task");
            e.String("python");
            e.Bytes(req.producers.at(it->second.producer));
            e.String(it->second.text);
            p.identity = h.Final();
            pt = std::move(p);
            pyTask = true;
        } else {
            auto p = pythonToolchain(*req.config, req.own_toolchain);
            if (auto* e = std::get_if<std::string>(&p)) {
                res.error = remoteToolchain_ && !req.own_toolchain ? std::format("{}: {}", req.name, *e) : *e;
                return res;
            }
            pt = std::get<ident::PythonToolchain>(p);
        }
    }
    // A job that uses perl: the configuration's perl toolchain, or the
    // builtin perl if it names none (PERL-001 rules 1 and 11); a task's
    // interpreter (rule 12), whose identity is its kind and the fingerprint
    // of the job that produces it; or in an image, the image's perl.
    std::optional<ident::PerlToolchain> plt;
    bool perlTask = false;  // a task provides the interpreter (rule 12)
    if (plJob) {
        if (image) {
            auto found = inRoot(*image, "perl");
            auto exe = found ? resolvedInRoot(*image, *found) : std::nullopt;
            if (!exe) {
                res.error = std::format("{}: the image {} of the configuration \"{}\" has no perl on its PATH {}", req.name, image->fs.digest,
                                        req.config->name, image->path);
                return res;
            }
            ident::PerlToolchain p;
            p.exe = *exe;
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("root-perl-toolchain");
            e.String(image->fs.digest);
            e.String(p.exe);
            p.identity = h.Final();
            plt = std::move(p);
        } else if (auto it = job.fields.find(perl::TaskInterpreterField); it != job.fields.end() && !it->second.producer.empty()) {
            ident::PerlToolchain p;
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("perl-toolchain-task");
            e.String("perl");
            e.Bytes(req.producers.at(it->second.producer));
            e.String(it->second.text);
            p.identity = h.Final();
            plt = std::move(p);
            perlTask = true;
        } else {
            auto p = perlToolchain(*req.config, req.own_toolchain);
            if (auto* e = std::get_if<std::string>(&p)) {
                res.error = std::format("{}: {}", req.name, *e);
                return res;
            }
            plt = std::get<ident::PerlToolchain>(p);
        }
    }
    // The identity the job's fingerprint covers of its perl toolchain: its
    // interpreter's, with the modules file's content if it sets modules
    // (PERL-001 rule 9).
    std::optional<ident::Digest> perlIdentity;
    if (plt) {
        perlIdentity = plt->identity;
        if (auto it = job.fields.find(perl::ModulesField); it != job.fields.end()) perlIdentity = ident::PerlModulesIdentity(plt->identity, it->second.Plain());
    }
    // The perl.lib job uses no C/C++ toolchain, nor does a plain job that
    // runs perl in a configuration that names none.
    const bool perlOnly =
        plJob && !req.task_toolchain && (job.kind == "perl.lib" || (job.kind == "job" && !req.config->CxxToolchain()));
    // A doxygen job uses no C/C++ toolchain (DOCS-002 rule 8).
    const bool doxygenJob = job.kind == "doxygen";
    // Nor do helm.template and kustomize.build, which run only their host
    // program (K8S-002, K8S-003).
    const bool k8sJob = k8s::RunsHost(job.kind);
    // A zig.build or zig.test job runs the configuration's zig toolchain
    // (ZIG-001, ZIG-002), and no C/C++ toolchain.
    const bool zigJob = zig::IsPrimitive(job.kind);
    std::optional<ident::ZigToolchain> zt;
    if (zigJob) {
        // Inside an image, the image's zig (ZIG-001 rule 12, SANDBOX-008):
        // without one, the job fails naming zig, the image and the
        // configuration.
        auto z = image ? rootZigToolchain(*req.config, *image) : zigToolchain(*req.config, req.own_toolchain);
        if (auto* e = std::get_if<std::string>(&z)) {
            res.error = image || (remoteToolchain_ && !req.own_toolchain) ? std::format("{}: {}", req.name, *e) : *e;
            return res;
        }
        zt = std::get<ident::ZigToolchain>(z);
    }
    // A dotnet.compile or dotnet.bin job runs the configuration's dotnet
    // toolchain (DOTNET-003), and no C/C++ toolchain; so does a job that
    // runs a .NET program as a tool (DOTNET-003 rule 7).
    const bool dotnetJob = dotnet::IsPrimitive(job.kind) || req.dotnet_config;
    std::optional<ident::DotnetToolchain> dt;
    std::optional<ident::Digest> dotnetIdentity;
    // A task provides the SDK (DOTNET-001 rule 4): the job reads its dotnet
    // root, found where it is staged below. Its identity is its kind, its
    // target framework and the fingerprint of the job that produces it,
    // with the root's path; a dotnet.bin job of a definition that sets
    // target_framework reads nothing of it (DOTNET-003 rule 8).
    const dsl::Value* dotnetTaskRoot = nullptr;
    if (auto it = job.fields.find(dotnet::TaskRootField); dotnetJob && it != job.fields.end() && !it->second.producer.empty()) dotnetTaskRoot = &it->second;
    const bool dotnetTask = dotnetJob && job.fields.contains(dotnet::TaskFrameworkField);
    if (dotnetTask) {
        ident::DotnetToolchain d;
        d.target_framework = job.fields.at(dotnet::TaskFrameworkField).Plain();
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("dotnet-toolchain-task");
        e.String("dotnet");
        e.String(d.target_framework);
        if (dotnetTaskRoot) {
            e.Bytes(req.producers.at(dotnetTaskRoot->producer));
            e.String(dotnetTaskRoot->text);
        }
        d.identity = h.Final();
        dt = std::move(d);
        dotnetIdentity = dt->identity;
        if (auto it = job.fields.find(dotnet::LockTextField); it != job.fields.end()) dotnetIdentity = ident::DotnetPackagesIdentity(dt->identity, it->second.Plain());
    } else if (dotnetJob) {
        auto d = dotnetToolchain(dotnet::IsPrimitive(job.kind) || !req.dotnet_config ? *req.config : *req.dotnet_config, req.own_toolchain);
        if (auto* e = std::get_if<std::string>(&d)) {
            res.error = std::format("{}: {}", req.name, *e);
            return res;
        }
        dt = std::get<ident::DotnetToolchain>(d);
        // With packages, its identity covers the lock file's content too
        // (DOTNET-001 rule 11).
        dotnetIdentity = dt->identity;
        if (auto it = job.fields.find(dotnet::LockTextField); it != job.fields.end()) dotnetIdentity = ident::DotnetPackagesIdentity(dt->identity, it->second.Plain());
    }
    const bool dotnetOnly = dotnet::IsPrimitive(job.kind);
    // The launcher of a .NET program that the job runs as a tool is a
    // /bin/sh script (DOTNET-003 rules 6 and 7): the job runs /bin/sh as
    // the jobs of rule.cmake do.
    std::vector<std::string> systemPrograms = job.system_programs;
    if (req.dotnet_config && !dotnetOnly && (!req.dotnet_config->attrs.contains("os") || req.dotnet_config->attrs.at("os").Plain() != "windows") &&
        std::find(systemPrograms.begin(), systemPrograms.end(), "/bin/sh") == systemPrograms.end()) {
        systemPrograms.push_back("/bin/sh");
    }
    // A java.compile, java.list or java.test job runs the configuration's
    // java toolchain's JDK: the machine's, or a task's (JAVA-001 rule 3),
    // whose identity is its kind and the fingerprint of the job that
    // produces it. No Java job uses a C/C++ toolchain (JAVA-001, JAVA-003).
    const bool javaJob = java::IsPrimitive(job.kind);
    // A job that runs a Java program as a tool gets the java toolchain of
    // the tool task's configuration (JAVA-003 rule 6).
    const dsl::Config* toolJava = nullptr;
    if (!javaJob) {
        for (const auto& [name, tf] : req.tools) {
            if (tf.java_config) {
                toolJava = tf.java_config;
                break;
            }
        }
    }
    std::optional<ident::JavaToolchain> jdk;
    bool jdkTask = false;  // a task provides the JDK (rule 3)
    if ((javaJob && java::UsesJdk(job.kind)) || toolJava) {
        if (image) {
            res.error = std::format("{}: Java jobs can't run in a configuration with an image root", req.name);
            return res;
        }
        if (auto it = job.fields.find(java::TaskHomeField); javaJob && it != job.fields.end() && !it->second.producer.empty()) {
            ident::JavaToolchain j;
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("java-toolchain-task");
            e.String("java");
            e.Bytes(req.producers.at(it->second.producer));
            e.String(it->second.text);
            j.identity = h.Final();
            jdk = std::move(j);
            jdkTask = true;
        } else {
            auto j = javaToolchain(toolJava ? *toolJava : *req.config, req.own_toolchain);
            if (auto* e = std::get_if<std::string>(&j)) {
                res.error = remoteToolchain_ && !req.own_toolchain ? std::format("{}: {}", req.name, *e) : *e;
                return res;
            }
            jdk = std::get<ident::JavaToolchain>(j);
        }
    }
    // An npm.install, npm.run or npm.test job runs the configuration's node
    // toolchain: the machine's, or a task's (NODE-001 rule 2), whose
    // identity is its kind and the fingerprints of the jobs that produce
    // node and npm. Only an npm.install job that runs install scripts uses
    // the C/C++ toolchain (NODE-001 rule 8).
    const bool nodeJob = node::RunsNode(job.kind);
    const bool nodeOnly = nodeJob && !node::RunsInstallScripts(job);
    std::optional<ident::NodeToolchain> nt;
    bool nodeTask = false;  // a task provides node and npm (rule 2)
    if (nodeJob) {
        if (image) {
            res.error = std::format("{}: npm jobs can't run in a configuration with an image root", req.name);
            return res;
        }
        auto nodeField = job.fields.find(node::TaskNodeField);
        auto npmField = job.fields.find(node::TaskNpmField);
        if (nodeField != job.fields.end() && npmField != job.fields.end() && !nodeField->second.producer.empty() && !npmField->second.producer.empty()) {
            ident::NodeToolchain n;
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("node-toolchain-task");
            e.String("node");
            for (const auto* v : {&nodeField->second, &npmField->second}) {
                e.Bytes(req.producers.at(v->producer));
                e.String(v->text);
            }
            n.identity = h.Final();
            nt = std::move(n);
            nodeTask = true;
        } else {
            auto n = nodeToolchain(*req.config, req.own_toolchain);
            if (auto* e = std::get_if<std::string>(&n)) {
                res.error = remoteToolchain_ && !req.own_toolchain ? std::format("{}: {}", req.name, *e) : *e;
                return res;
            }
            nt = std::get<ident::NodeToolchain>(n);
        }
    }
    if (trace && (pyJob || plJob)) trace->Unsupported("an interpreter");
    // The toolchain: a task's (DSL-016), whose identity is its kind and the
    // fingerprints of the jobs that produce it, or the machine's.
    Toolchain t;
    if (req.task_toolchain && !pyJob && !zigJob && !doxygenJob && !k8sJob && !dotnetOnly && !javaJob && !nodeOnly) {
        const TaskToolchain& tt = *req.task_toolchain;
        t.spec.kind = tt.kind;
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("toolchain-task");
        e.String(tt.kind);
        std::vector<std::pair<std::string, const dsl::Value*>> fields = {{"cc", &tt.cc}, {"cxx", &tt.cxx}, {"ar", &tt.ar}};
        if (tt.sysroot) fields.emplace_back("sysroot", &*tt.sysroot);
        // An msvc toolchain's link and directories (DSL-016 rule 6).
        if (tt.link) fields.emplace_back("link", &*tt.link);
        // Its resource compiler (CXX-017 rule 10).
        if (tt.rc) fields.emplace_back("rc", &*tt.rc);
        for (const auto& v : tt.incpaths) fields.emplace_back("incpath", &v);
        for (const auto& v : tt.libpaths) fields.emplace_back("libpath", &v);
        // The run-time library directories it names (DSL-034 rule 10).
        for (const auto& v : tt.runtime_libpaths) fields.emplace_back("runtime_libpath", &v);
        e.List(fields.size());
        for (const auto& [name, v] : fields) {
            e.String(name);
            e.Bytes(req.producers.at(v->producer));
            e.String(v->text);
        }
        t.identity = h.Final();
    } else if (image) {
        // Inside the image, identified by its digest (SANDBOX-008). A job
        // that uses no toolchain, such as one that runs the image's python3,
        // runs in an image that has none: the digest identifies it.
        // On a worker, the drivers the client found there, or none.
        std::variant<Toolchain, std::string> tc =
            req.root_toolchain_given && !req.root_toolchain
                ? std::variant<Toolchain, std::string>(std::format("the job's description names no C/C++ toolchain in the image {}", image->fs.digest))
                : rootToolchain(*req.config, *image, req.root_toolchain ? &*req.root_toolchain : nullptr);
        if (auto* e = std::get_if<std::string>(&tc)) {
            // A go job uses it with cgo, a rust job when it links with it.
            bool uses = (cxx::IsPrimitive(job.kind) && !goJob && !rustJob && !zigJob && !javaJob) || cgo || rustCxx;
            auto placeholders = [&](const dsl::Value& a) {
                for (const auto& s : a.segments) {
                    if (s.kind == dsl::Segment::Kind::placeholder && s.text.starts_with("toolchain.")) uses = true;
                }
            };
            for (const auto& a : runArgs) placeholders(a);
            for (const auto& [name, lines] : job.files) {
                for (const auto& l : lines) placeholders(l);
            }
            if (uses) {
                res.error = std::format("{}: {}", req.name, *e);
                return res;
            }
        } else {
            t = std::get<Toolchain>(std::move(tc));
            res.root_toolchain = RootDrivers{t.spec.kind, t.spec.cc, t.spec.cxx, t.spec.ar};
        }
    } else if (((!goJob && !rustJob) || cgo || rustCxx) && !pyJob && !zigJob && !perlOnly && !doxygenJob && !k8sJob && !dotnetOnly && !javaJob && !nodeOnly) {
        auto tc = toolchain(*req.config, req.own_toolchain);
        if (auto* e = std::get_if<std::string>(&tc)) {
            // A toolchain no worker has names the job too (DIST-001).
            res.error = remoteToolchain_ && !req.own_toolchain ? std::format("{}: {}", req.name, *e) : *e;
            return res;
        }
        t = std::get<Toolchain>(std::move(tc));
        if (trace) trace->Note(KeptRead::Kind::toolchain, req.config->name, t.identity);
    }
    res.nix_toolchain = t.nix.has_value();
    // The toolchains it runs, for a bill of materials (SBOM-001 rule 7).
    if (req.version && !image) {
        // Each by its name as the configuration names it (rule 18).
        auto nameOf = [](const dsl::Toolchain* tc, const std::string& kind) { return tc ? tc->name : kind; };
        const std::string cxxName = nameOf(req.config->CxxToolchain(), req.task_toolchain ? req.task_toolchain->kind : t.spec.kind);
        if (req.task_toolchain && !pyJob && !zigJob) {
            res.toolchains_used.push_back(sbom::ToolchainUse{req.task_toolchain->kind, "", {}, req.task_toolchain->cc.producer, "", cxxName});
        } else if (!t.spec.kind.empty()) {
            res.toolchains_used.push_back(sbom::ToolchainUse{t.spec.kind, t.spec.version, t.nix ? t.nix->store_paths : std::vector<std::string>{}, "", "", cxxName});
        }
        if (gt) res.toolchains_used.push_back(sbom::ToolchainUse{"go", gt->version, gt->store_paths, "", "", nameOf(req.config->GoToolchain(), "go")});
        if (rt) res.toolchains_used.push_back(sbom::ToolchainUse{"rust", rt->version, rt->store_paths, "", "", nameOf(req.config->RustToolchain(), "rust")});
        if (pt) res.toolchains_used.push_back(sbom::ToolchainUse{"python", pt->version, pt->store_paths, "", "", nameOf(req.config->PythonToolchain(), "python")});
        if (zt) res.toolchains_used.push_back(sbom::ToolchainUse{"zig", zt->version, zt->store_paths, "", "", nameOf(req.config->ZigToolchain(), "zig")});
    }

    // ---- the fingerprint (IDENT-001)
    ident::JobInfluences inf;
    inf.kind = job.kind;
    // A check job's fingerprint never covers a task (DSL-044 rule 4): the
    // call gives the same job in every task.
    const bool checkJob = job.kind == cxx::CheckKind;
    inf.task = checkJob ? std::string() : req.FingerprintTask();
    // A cmake.edge job's command holds what its params change, so that an
    // edge configure doesn't change keeps its fingerprint (CMAKE-002). So
    // does a googletest job's: its fingerprint covers its program and the
    // googletest options its command holds (CXX-007, CXX-008), so that a
    // listing stays cached when only the options of its suite jobs change.
    // So do the jobs of rule.cmake.test and rule.meson.test, whose commands
    // and spec hold what changes what they run (CMAKE-003 rule 10).
    if (!edge && !cxx::googletest::IsPrimitive(job.kind) && !cmake::testrun::IsPrimitive(job.kind)) {
        inf.params = req.params;
        inf.config_reads = req.config_reads;
    }
    inf.target_os = req.config->attrs.at("os").Plain();
    inf.target_arch = req.config->attrs.at("arch").Plain();
    inf.toolchain = t.identity;
    // A rule.ninja job's ninja.env (NINJA-001 rule 2).
    if (ninjaJob) {
        if (auto it = job.fields.find("env"); it != job.fields.end()) {
            for (const auto& [k, v] : it->second.entries) {
                inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, "env", {}}, {ident::ArgPart::Kind::text, k, {}}, {ident::ArgPart::Kind::text, v.Plain(), {}}});
            }
        }
    }
    if (image) inf.root = image->fs.digest;  // SANDBOX-008
    // A go job's: its go toolchain's identity, and with cgo also its C/C++
    // toolchain's (GO-001 rule 6, IDENT-001 rule 15).
    if (gt) {
        if (cgo) {
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("go-cgo-toolchains");
            e.Bytes(gt->identity);
            e.Bytes(t.identity);
            inf.toolchain = h.Final();
        } else {
            inf.toolchain = gt->identity;
        }
    }
    // A rust job's: its rust toolchain's identity for its target, and its
    // C/C++ toolchain's, which links it (RUST-001 rule 7, IDENT-001); when
    // it cross-compiles, also the host configuration's, which links its
    // build scripts (rule 8).
    if (rt) {
        inf.toolchain = ident::RustJobIdentity(rt->identity, rustTarget, rustCxx ? std::optional<ident::Digest>(t.identity) : std::nullopt,
                                               hostLinker ? std::optional<ident::Digest>(hostLinker->identity) : std::nullopt);
    }
    // A python job's: its interpreter's identity; the environment's counts
    // through the python.venv job's fingerprint (PYTHON-001 rule 8).
    if (pt) inf.toolchain = pt->identity;
    // A zig job's: its zig toolchain's identity; its target is in its
    // command (ZIG-001 rule 10).
    if (zt) inf.toolchain = zt->identity;
    // A dotnet job's: its dotnet toolchain's identity, with the lock's
    // content (DOTNET-001 rules 3 and 11, DOTNET-003 rule 8); a job that
    // runs a .NET program as a tool, with its C/C++ toolchain's.
    if (dotnetIdentity) {
        if (job.kind == "dotnet.bin") {
            // A dotnet.bin job's: only the target framework of its
            // toolchain, not the SDK (DOTNET-003 rule 8).
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("dotnet-bin");
            e.String(dt->target_framework);
            inf.toolchain = h.Final();
        } else if (dotnetOnly) {
            inf.toolchain = *dotnetIdentity;
        } else {
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("dotnet-tool-toolchains");
            e.Bytes(*dotnetIdentity);
            e.Bytes(inf.toolchain);
            inf.toolchain = h.Final();
        }
    }
    // A Java job's: its JDK's identity, with the content of the toolchain's
    // lock file when it sets artifacts (JAVA-001 rule 10).
    if (jdk && javaJob) {
        inf.toolchain = jdk->identity;
        if (auto it = job.fields.find(java::LockTextField); it != job.fields.end()) inf.toolchain = ident::JavaLockIdentity(jdk->identity, it->second.Plain());
    }
    // A job that runs node: the node toolchain's identity, with the C/C++
    // toolchain's when it runs install scripts (NODE-001 rule 9).
    if (nt) {
        if (nodeOnly) {
            inf.toolchain = nt->identity;
        } else {
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("npm-install-scripts-toolchains");
            e.Bytes(nt->identity);
            e.Bytes(inf.toolchain);
            inf.toolchain = h.Final();
        }
    }
    // A job that runs a Java program as a tool: the JDK's identity with its
    // own toolchain's (JAVA-003 rule 6).
    if (jdk && toolJava) {
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("java-tool-toolchains");
        e.Bytes(jdk->identity);
        e.Bytes(inf.toolchain);
        inf.toolchain = h.Final();
    }
    // A job that uses perl: its perl toolchain's identity, with the C/C++
    // toolchain's it also uses (PERL-001 rules 9 and 10).
    if (perlIdentity) {
        ident::Hasher h;
        ident::Encoder e(h);
        e.Field("perl-job-toolchains");
        e.Bytes(*perlIdentity);
        e.Bytes(inf.toolchain);
        inf.toolchain = h.Final();
    }
    // With --remote, the identities the scheduler chose of the toolchains
    // it uses, which the workers it is assigned to must offer
    // (JobDescription.toolchains, DIST-001): not a task's, a Nix toolchain
    // of the build's environment or one inside an image.
    if (remoteToolchain_ && !req.own_toolchain && !image) {
        auto chosen = [&](const ident::Digest& id) {
            if (id != ident::Digest{} && std::find(res.toolchains.begin(), res.toolchains.end(), id) == res.toolchains.end()) res.toolchains.push_back(id);
        };
        const bool cxxUsed = ((!goJob && !rustJob) || cgo || rustCxx) && !pyJob && !zigJob && !perlOnly && !doxygenJob && !k8sJob && !dotnetOnly && !javaJob && !nodeOnly &&
                             !req.task_toolchain;
        if (cxxUsed && t.chosen) chosen(t.identity);
        if (gt && gt->store_paths.empty()) chosen(gt->identity);
        if (rt && rt->store_paths.empty()) chosen(rt->identity);
        if (zt && zt->store_paths.empty()) chosen(zt->identity);  // ZIG-001
        if (dt && !dotnetTask && dt->store_paths.empty()) chosen(dt->identity);  // DOTNET-001: not a task's (rule 4)
        if (jdk && !jdkTask && jdk->store_paths.empty()) chosen(jdk->identity);  // JAVA-001
        if (nt && !nodeTask && nt->store_paths.empty()) chosen(nt->identity);     // NODE-001
        // A python job's interpreter, whether or not the client has one
        // (DIST-001 rules 10 and 35, PYTHON-001).
        if (pt && !pyTask && pt->store_paths.empty()) chosen(pt->identity);
        // A perl job's interpreter (DIST-001 rule 10, PERL-001 rule 10).
        if (plt && !perlTask && plt->store_paths.empty()) chosen(plt->identity);
        if (hostLinker && hostLinker->chosen) chosen(hostLinker->identity);
    }
    // A compile's inputs after its source are its candidate headers, which
    // count only by path (IDENT-002); their contents count through the
    // include record that matches. A cmake.edge job with a depfile counts
    // as a compile, whose candidate headers are the files of srcdir and of
    // the configure job's artifact (CMAKE-002).
    // So does a plain job that declares candidates and a depfile, whose
    // candidates are its candidate headers (IDENT-002).
    // So do a go.build job and a go.test job with parallel = false, whose
    // candidates are the files below the module (GO-001, GO-002).
    // So does a rust.test job that a rust.list job created, whose
    // candidates are the other packages' files (RUST-002).
    const bool depfileJob = (job.kind == "job" || goJob || rustJob) && !job.depfile.empty();
    // A cxx.tidy job reads its source's headers as a compile does, and
    // counts them the same way (CXX-010 rule 8).
    const bool tidyJob = job.kind == "cxx.tidy";
    // A cxx.pch job is a compile of its header (CXX-016 rule 10).
    const bool cxxCompile = job.kind == "cxx.compile" || job.kind == "cxx.pch";
    const bool compile = cxxCompile || tidyJob || depfileEdge || depfileJob;
    std::shared_ptr<const CandidateSet> edgeCandidates;
    if (depfileEdge) {
        if (!srcdir || (!configured && !ninjaJob)) {
            res.error = std::format("{}: the job has no srcdir or configure job", req.name);
            return res;
        }
        auto cs = candidateSet(req, root, ninjaTree ? *ninjaTree : *srcdir, configured);
        if (auto* e = std::get_if<std::string>(&cs)) {
            res.error = *e;
            return res;
        }
        if (std::holds_alternative<std::monostate>(cs)) {
            // An artifact it reads isn't here yet: known once it has run.
            if (req.lookup_only) {
                res.unknown = true;
                return res;
            }
            res.error = std::format("{}: the configure job's artifact isn't in the local cache", req.name);
            return res;
        }
        edgeCandidates = std::get<std::shared_ptr<const CandidateSet>>(cs);
        inf.candidate_headers.push_back(edgeCandidates->summary);
    }
    // The files of the configure job's artifact that a cmake.edge job reads
    // count by their contents, so that configuring again doesn't change it.
    std::optional<std::map<std::string, cache::FileEntry>> configuredFiles;
    if ((edge || testJob) && configured) {
        auto a = cache_.Read(ident::Hex(req.producers.at(configured->producer)), !req.inspect);
        if (auto* art = std::get_if<cache::Artifact>(&a)) {
            configuredFiles.emplace();
            for (const auto& f : art->files) configuredFiles->emplace(f.path, f);
        }
    }
    // A job that a for each over outputs("<dir>/<pattern>") created counts
    // the files of its creating job it reads by content, so that a file
    // that didn't change keeps its fingerprint when the creating job ran
    // again (DSL-031 rule 5).
    std::string createdBy;
    for (const auto& [n, lines] : job.files) {
        if (n != dsl::CreatedJobFile) continue;
        for (const auto& l : lines) {
            if (l.IsPlainString() && l.Plain().starts_with("by ")) createdBy = l.Plain().substr(3);
        }
    }
    if (trace && !createdBy.empty()) trace->Unsupported("a job that another job created");
    std::optional<std::map<std::string, cache::FileEntry>> creatingFiles;
    if (auto p = req.producers.find(createdBy); !createdBy.empty() && p != req.producers.end()) {
        auto a = cache_.Read(ident::Hex(p->second), !req.inspect);
        if (auto* art = std::get_if<cache::Artifact>(&a)) {
            creatingFiles.emplace();
            for (const auto& f : art->files) creatingFiles->emplace(f.path, f);
        }
    }
    // A lookup's hashing of its inputs stops between files once abandon
    // says so, as when the build stops (ENGINE-003 rule 14): cancelled.
    auto lookupAbandoned = [&] {
        if (!req.lookup_only || !req.abandon || !req.abandon()) return false;
        res.cancelled = true;
        return true;
    };
    struct Candidate {
        std::string key;       // its path in include records
        ident::Digest hash{};  // its content now
        const dsl::Value* value = nullptr;
    };
    std::vector<Candidate> candidates;        // once the job runs
    std::vector<std::string> candidateFiles;  // workspace candidates, to mount, once the job runs
    // The job's candidate headers, by their paths (IDENT-002), as the
    // compiles with the same ones share them; and the contents of the
    // generated ones, by position.
    CandidateView candidateValues;
    std::shared_ptr<const CandidateList> candidateKeys;
    std::map<std::uint32_t, ident::Digest> generatedNow;
    // Checks them, in order: false if the job's fingerprint can't be
    // computed, with res saying why. A workspace file the workspace index's
    // snapshot has, readable, needs no check; the contents of the others are
    // looked up only for the headers of include records.
    // A compile whose fingerprint may be kept from an earlier build
    // (IDENT-004): its candidates are then counted by one hash of the list
    // and their contents, and listed only if no fingerprint is kept under
    // the key that gives. Not where its influences are shown or sent, for
    // a version, for jolt compdb, or after a failure; not a compile whose
    // headers needn't be candidates (CMAKE-001, NINJA-001).
    const bool keepsFingerprint = keptFps_ && compile && !edgeCandidates && !req.inspect && !req.describe && !req.version && !req.compdb && !req.after_failure;
    std::optional<ident::Digest> keptCandidates;
    std::span<const dsl::Value> laterValues;
    std::optional<dsl::CowVector<dsl::Value>> laterList;
    // The storage of the candidates read as values: candidateValues is
    // its runs.
    std::shared_ptr<const std::vector<dsl::Value>> candidateStorage;
    // Of a list that is the whole of a storage, or of values: a list that
    // is kept as what it adds to another is made only when its values are
    // read, which they aren't while a fingerprint is kept under its key;
    // a list in runs, as a task's headers with its dependencies' are, is
    // never made for it.
    auto addCandidates = [&](std::span<const dsl::Value> values, const dsl::CowVector<dsl::Value>* list = nullptr, bool now = false) -> bool {
        const char* what = depfileJob ? "candidate" : "header";
        if (keepsFingerprint && !now) {
            if (lookupAbandoned()) return false;
            if (auto c = list ? candidateContent(*list, root, &req.producers) : candidateContent(values, root, &req.producers)) {
                keptCandidates = c;
                if (trace) trace->candidates = c;
                laterValues = values;
                if (list) laterList = *list;
                return true;
            }
        }
        // Candidates that aren't counted by one hash (IDENT-005 rule 2 b).
        if (trace && !now) trace->Unsupported("candidate headers that one hash doesn't count");
        std::shared_ptr<const std::vector<dsl::Value>> storage;
        if (list) {
            storage = list->Hold();
            candidateStorage = storage;
            candidateValues = CandidateView(*list);
        } else {
            candidateValues = CandidateView(values);
        }
        candidateKeys = candidateList(candidateValues, root, storage);
        for (std::uint32_t k : candidateKeys->checked) {
            if (lookupAbandoned()) return false;
            const dsl::Value& in = candidateValues[k];
            // A version reads no producer's artifact (SBOM-001 rule 4).
            if (req.version && !in.producer.empty()) continue;
            if (in.producer.empty()) {
                if (!index_.Hash(slash(root, in.text))) {
                    res.error = std::format("{}:{}:{}: the {} {} can't be read", job.file, job.pos.line, job.pos.col, what, in.text);
                    return false;
                }
                continue;
            }
            auto a = cache_.Read(ident::Hex(req.producers.at(in.producer)), !req.inspect);
            bool found = false;
            ident::Digest hash{};
            if (auto* art = std::get_if<cache::Artifact>(&a)) {
                for (const auto& f : art->files) {
                    if (f.path == in.text) {
                        hash = cache::ContentDigest(f);
                        found = true;
                    }
                }
            }
            if (!found && req.lookup_only) {
                // Its producer hasn't run yet: the compile's fingerprint
                // is known once it has run, after its producer (IDENT-002).
                res.unknown = true;
                return false;
            }
            if (!found) {
                res.error = std::format("{}: the generated {} {} isn't in the local cache", req.name, what, in.text);
                return false;
            }
            generatedNow[k] = hash;
        }
        // Their paths, which the base fingerprint covers: as the job lists
        // them where its influences are shown or sent (ENGINE-009,
        // DIST-001), otherwise sorted once for every compile that has them.
        if (req.inspect || req.describe) {
            candidateValues.Each([&](std::size_t, const dsl::Value& in) {
                inf.candidate_headers.push_back(in.producer.empty() ? in.text : in.producer + ":" + in.text);
                return true;
            });
        } else if (!candidateValues.empty()) {
            inf.encoded_candidate_headers = candidateKeys->encoded;
        }
        return true;
    };
    for (std::size_t k = 0; k < job.inputs.size(); ++k) {
        if (lookupAbandoned()) return res;
        // A compile's candidate headers follow its source: not read here,
        // which would make a list that is kept as what it adds to another.
        if ((cxxCompile || tidyJob) && k > 0) break;
        const auto& in = job.inputs[k];
        // A list job reads only the configure job's artifact: the imported
        // jobs' outputs are named only to make its test jobs (CMAKE-003
        // rule 10).
        if (testList && configured && !in.producer.empty() && in.producer != configured->producer) continue;
        if ((edge || testJob) && configured && in.producer == configured->producer) {
            const cache::FileEntry* f = nullptr;
            if (configuredFiles) {
                if (auto it = configuredFiles->find(in.text); it != configuredFiles->end()) f = &it->second;
            }
            if (!f && req.lookup_only && !configuredFiles) {
                res.unknown = true;  // its producer's artifact isn't here yet
                return res;
            }
            if (!f) {
                res.error = std::format("{}: {} isn't in the configure job's artifact", req.name, in.text);
                return res;
            }
            // A symbolic link by its target (IDENT-001, CACHE-004), an empty
            // directory by its path (CACHE-005).
            inf.inputs.push_back(ident::FileId{in.producer + ":" + in.text, f->hash, f->executable,
                                               f->IsLink() ? std::optional(f->link_target) : std::nullopt, f->IsDirectory()});
            continue;
        }
        if (in.producer.empty()) {
            auto id = ident::IdentifyFile(root, in.text, &index_);
            if (auto* e = std::get_if<std::string>(&id)) {
                res.error = std::format("{}:{}:{}: the input {}", job.file, job.pos.line, job.pos.col, *e);
                return res;
            }
            if (trace) trace->Note(KeptRead::Kind::file, in.text, answerOf(std::get<ident::FileId>(id)));
            inf.inputs.push_back(std::get<ident::FileId>(id));
        } else if (!createdBy.empty() && in.producer == createdBy && !in.text.ends_with("/")) {
            if (!creatingFiles && req.lookup_only) {
                res.unknown = true;  // its creating job's artifact isn't here yet
                return res;
            }
            if (!creatingFiles || !creatingFiles->contains(in.text)) {
                res.error = std::format("{}: {} isn't in the artifact of the job that created it", req.name, in.text);
                return res;
            }
            inf.generated.push_back(ident::GeneratedInput{req.producers.at(in.producer), in.text});
        } else {
            inf.generated.push_back(ident::GeneratedInput{req.producers.at(in.producer), in.text});
        }
    }
    // The candidates of an assembly source's compile, and of every compile
    // with msvc, count by content too, after its source, whether or not
    // its compiler reports reading them (IDENT-002 rule 15); they are
    // staged as its candidate headers.
    if (cxxCompile && cxx::CandidatesCountByContent(job.language, t.spec.kind)) {
        if (auto it = job.fields.find("candidates"); it != job.fields.end()) {
            for (const auto& in : it->second.items) {
                if (in.kind != dsl::Value::Kind::path) continue;
                if (!in.producer.empty()) {
                    inf.generated.push_back(ident::GeneratedInput{req.producers.at(in.producer), in.text});
                    continue;
                }
                auto id = ident::IdentifyFile(root, in.text, &index_);
                if (auto* e = std::get_if<std::string>(&id)) {
                    res.error = std::format("{}:{}:{}: the candidate {}", job.file, job.pos.line, job.pos.col, *e);
                    return res;
                }
                if (trace) trace->Note(KeptRead::Kind::file, in.text, answerOf(std::get<ident::FileId>(id)));
                inf.inputs.push_back(std::get<ident::FileId>(id));
            }
        }
    }
    // The joined candidates outlive the block: addCandidates keeps their
    // span (candidateValues), which the candidates are read from further on.
    dsl::CowVector<dsl::Value> joined;
    // A cxx.tidy job's .clang-tidy files, among its candidates, count by
    // content: clang-tidy reads them, but its dependency file doesn't name
    // them (CXX-010 rules 4 and 8).
    if (tidyJob) {
        for (std::size_t k = 1; k < job.inputs.size(); ++k) {
            const auto& in = job.inputs[k];
            if (!in.producer.empty() || filepath::Base(in.text).str() != ".clang-tidy") continue;
            auto id = ident::IdentifyFile(root, in.text, &index_);
            if (auto* e = std::get_if<std::string>(&id)) {
                res.error = std::format("{}:{}:{}: the input {}", job.file, job.pos.line, job.pos.col, *e);
                return res;
            }
            inf.inputs.push_back(std::get<ident::FileId>(id));
        }
    }
    // A compile that force-includes a header without its precompiled
    // header counts the header by content, as an input (CXX-016 rule 11);
    // one that uses the precompiled header counts it by the fingerprint of
    // the cxx.pch job, as its argument names it.
    if (auto h = job.fields.find("pch"); (job.kind == "cxx.compile" || tidyJob) && h != job.fields.end() && h->second.kind == dsl::Value::Kind::path &&
                                         !job.fields.contains(cxx::PrecompiledField)) {
        const dsl::Value& in = h->second;
        if (!in.producer.empty()) {
            inf.generated.push_back(ident::GeneratedInput{req.producers.at(in.producer), in.text});
        } else {
            auto id = ident::IdentifyFile(root, in.text, &index_);
            if (auto* e = std::get_if<std::string>(&id)) {
                res.error = std::format("{}:{}:{}: the header {}", job.file, job.pos.line, job.pos.col, *e);
                return res;
            }
            if (trace) trace->Note(KeptRead::Kind::file, in.text, answerOf(std::get<ident::FileId>(id)));
            inf.inputs.push_back(std::get<ident::FileId>(id));
        }
    }
    if ((cxxCompile || tidyJob) && job.inputs.size() > 1) {
        // The source, then the candidate headers: the task's shared list
        // when the compile has one (CXX-002, IDENT-002), or the rest of
        // the compile's own list, as a compile whose source is a candidate
        // header too has, and a worker's or an included workspace's job;
        // for a list that is partly shared otherwise, one storage of its
        // own candidates and the shared list, which the compiles with the
        // same ones share. A copy per compile would be held by every
        // compile waiting for its CPUs.
        const dsl::CowVector<dsl::Value>& shared = job.inputs.Tail();
        if (!shared.empty() && job.inputs.size() - shared.size() == 1) {
            if (!addCandidates({}, &shared)) return res;
        } else if (shared.empty()) {
            if (!addCandidates(job.inputs.Head().subspan(1))) return res;
        } else {
            // Own candidates before the shared list: one storage for the
            // compiles with the same ones, as a task's are.
            joined = dsl::CowVector<dsl::Value>(joinedCandidates(job.inputs.Head().subspan(1), shared.Share()));
            if (!addCandidates({}, &joined)) return res;
        }
    }
    if (depfileJob) {
        if (!addCandidates(job.candidates)) return res;
    }
    std::map<std::string, Host> hosts;
    for (const auto& name : job.hosts) {
        if (image) {
            // On the image's PATH, identified by the image's digest and its
            // path there (SANDBOX-008, DSL-015): everything of the image is
            // readable, its dirs included.
            auto exe = inRoot(*image, name);
            if (!exe) {
                res.error = std::format("{}: the host program {} isn't on the PATH {} of the image {} of its root task \"{}\"", req.name, name,
                                        image->path, image->fs.digest, req.root->task);
                return res;
            }
            Host h;
            h.exe = *exe;
            h.hash = rootIdentity(*image, *exe);
            inf.hosts.emplace_back(name, h.hash);
            hosts.emplace(name, std::move(h));
            continue;
        }
        auto h = host(req.workspace, name, *req.config);
        if (auto* e = std::get_if<std::string>(&h)) {
            res.error = *e;
            return res;
        }
        hosts.emplace(name, std::get<Host>(h));
        if (const auto& store = hosts.at(name).store) inf.store_hosts.emplace_back(name, *store);
        else inf.hosts.emplace_back(name, hosts.at(name).hash);
        // The interpreter it runs through, like a host program (MESON-001).
        const auto& interpreters = hosts.at(name).interpreters;
        for (std::size_t k = 0; k < interpreters.size(); ++k) {
            std::string iname = std::format("{}.interpreter{}", name, k + 1 < interpreters.size() ? std::format(".{}", k) : std::string());
            if (auto* d = std::get_if<ident::Digest>(&interpreters[k].second)) inf.hosts.emplace_back(iname, *d);
            else inf.store_hosts.emplace_back(iname, std::get<ident::StorePathFile>(interpreters[k].second));
        }
    }
    // Programs at fixed paths, as /bin/sh, by the hash of the file they
    // resolve to, like host programs (CMAKE-001, DSL-015).
    // Inside the build's Nix environment by store path (DIST-005).
    for (const auto& p : systemPrograms) {
        // Inside the image by its digest and path (SANDBOX-008).
        if (image) {
            if (!isRegular(inside(image->fs, p))) {
                res.error = std::format("{}: {} isn't in the image {} of its root task \"{}\"", req.name, p, image->fs.digest, req.root->task);
                return res;
            }
            inf.hosts.emplace_back("system:" + p, rootIdentity(*image, p));
            continue;
        }
        auto id = identify(p);
        if (!id) {
            res.error = std::format("{}: {} isn't on {}", req.name, p, machineName());
            return res;
        }
        if (auto* d = std::get_if<ident::Digest>(&*id)) inf.hosts.emplace_back("system:" + p, *d);
        else inf.store_hosts.emplace_back("system:" + p, std::get<ident::StorePathFile>(*id));
    }
    // A test job of a coverage configuration runs its program through
    // Jolt's coverage helper and converts its data with the toolchain's
    // coverage tools, which its fingerprint covers (COVERAGE-001 rules 4
    // and 15). A toolchain without them fails the job.
    const bool covField = job.fields.contains("coverage") && job.fields.at("coverage").b;
    const bool covJob = (job.kind == "googletest.run" || job.kind == "googletest.suite") && covField;
    const bool lintJob = job.kind == "lint.run";  // LINT-001
    CoverageTools covTools;
    if (covJob) {
        if (image) {
            res.error = std::format("{}: coverage isn't supported for a test job in an image (SANDBOX-008)", req.name);
            return res;
        }
        if (req.task_toolchain) {
            // A toolchain from a task: the tools its export names, which the
            // session made paths of the task's outputs in the command; a
            // placeholder left is a tool it doesn't name (COVERAGE-001 rule
            // 4, DSL-016).
            std::vector<std::string> needed;
            if (req.task_toolchain->kind == "gcc") needed = {coverage::GcovPlaceholder};
            else if (req.task_toolchain->kind == "clang") needed = {coverage::ProfdataPlaceholder, coverage::LlvmCovPlaceholder};
            std::string missing;
            for (const auto& n : needed) {
                bool left = std::any_of(runArgs.begin(), runArgs.end(), [&](const dsl::Value& a) {
                    return std::any_of(a.segments.begin(), a.segments.end(),
                                       [&](const dsl::Segment& seg) { return seg.kind == dsl::Segment::Kind::placeholder && seg.text == n; });
                });
                if (left) missing += (missing.empty() ? "" : " and ") + std::string(n).substr(10);
            }
            if (needed.empty()) missing = std::format("{} has no coverage support in Jolt", req.task_toolchain->kind);
            else if (!missing.empty()) missing = std::format("the export toolchain of the task \"{}\" names no {}", req.task_toolchain->task, missing);
            covTools.missing = missing;
        } else {
            covTools = findCoverageTools(t.spec, t.nix ? t.nix->store_paths : std::vector<std::string>{});
        }
        if (!covTools.missing.empty()) {
            const dsl::Toolchain* named = req.config ? req.config->CxxToolchain() : nullptr;
            res.error = std::format("{}: the toolchain \"{}\" has no coverage tools: {}", req.name, named ? named->name : t.spec.kind, covTools.missing);
            return res;
        }
        for (const auto& [name, p] : {std::pair{"toolchain.gcov", covTools.gcov}, std::pair{"toolchain.llvm_profdata", covTools.llvm_profdata},
                                      std::pair{"toolchain.llvm_cov", covTools.llvm_cov}}) {
            if (p.empty()) continue;
            auto id = identify(p);
            if (!id) {
                res.error = std::format("{}: {} can't be read", req.name, p);
                return res;
            }
            if (auto* d = std::get_if<ident::Digest>(&*id)) inf.hosts.emplace_back(name, *d);
            else inf.store_hosts.emplace_back(name, std::get<ident::StorePathFile>(*id));
        }
        // The workspaces of the compiles whose notes files it reads (DSL-022).
        std::set<std::string> wss;
        for (const auto& [id, ws] : req.coverage_workspaces) {
            if (!ws.empty()) wss.insert(ws);
        }
        for (const auto& ws : wss) inf.env.emplace_back("coverage.workspace " + ws, ws);
    }
    // A link that splits with a toolchain from a task runs the objcopy, or
    // dsymutil and strip, its export names, whose identity its fingerprint
    // covers: the fingerprint of the job that produces each and its path
    // there, as a cxx.tidy job's clang-tidy (CXX-015 rule 9, DSL-016). (Not
    // as a generated input, which a worker would make an input.)
    if (req.task_toolchain && job.kind == "cxx.link") {
        const TaskToolchain& tt = *req.task_toolchain;
        for (const auto& [p, v] : {std::pair{cxx::ObjcopyPlaceholder, &tt.objcopy}, std::pair{cxx::DsymutilPlaceholder, &tt.dsymutil},
                                   std::pair{cxx::StripPlaceholder, &tt.strip}}) {
            const std::string_view name = p;
            const bool named = std::any_of(runArgs.begin(), runArgs.end(), [&](const dsl::Value& a) {
                return std::any_of(a.segments.begin(), a.segments.end(),
                                   [&](const dsl::Segment& seg) { return seg.kind == dsl::Segment::Kind::placeholder && seg.text == name; });
            });
            if (!named || !*v) continue;
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("split-tool-task");
            e.Bytes(req.producers.at((*v)->producer));
            e.String((*v)->text);
            inf.hosts.emplace_back(std::string(name), h.Final());
        }
    }
    // A cxx.tidy job runs its toolchain's clang-tidy, whose identity its
    // fingerprint covers, and no compile's does (CXX-010 rules 8 and 9): a
    // toolchain task's, by the fingerprint of the job that produces it and
    // its path there; with --remote, the identity the scheduler chose among
    // the workers that report the chosen toolchain identity, never this
    // machine's (rule 12); otherwise the one this machine finds, which on
    // a worker is the one it reported.
    std::string tidyExe;
    std::vector<std::string> tidyMounts;
    if (tidyJob) {
        std::variant<ident::Digest, ident::StorePathFile> id;
        if (req.task_toolchain) {
            const TaskToolchain& tt = *req.task_toolchain;
            if (!tt.clang_tidy) {
                res.error = std::format("{}: the toolchain of the configuration \"{}\" is the task \"{}\"'s, whose export toolchain names no clang_tidy, "
                                        "which rule.cxx.tidy runs; a toolchain task exports it (export toolchain {{ clang_tidy = ... }})",
                                        req.name, req.config->name, tt.task);
                return res;
            }
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("clang-tidy-task");
            e.Bytes(req.producers.at(tt.clang_tidy->producer));
            e.String(tt.clang_tidy->text);
            id = h.Final();
        } else if (remoteToolchain_ && !req.own_toolchain && !image && t.chosen) {
            if (!remoteClangTidy_) {
                res.error = std::format("{}: no clang-tidy identity was chosen for the toolchain of the configuration \"{}\"", req.name, req.config->name);
                return res;
            }
            auto chosen = remoteClangTidy_(*req.config);
            if (auto* e = std::get_if<std::string>(&chosen)) {
                res.error = std::format("{}: {}", req.name, *e);
                return res;
            }
            id = std::get<ident::Digest>(chosen);
            res.clang_tidy = std::get<ident::Digest>(chosen);
            // This machine's own, which runs the job if the scheduler
            // assigns it to the client, which it does only if it has the
            // chosen identity (DIST-001 rule 27); none is needed to
            // fingerprint it (CXX-010-S16).
            auto found = clangTidy(*req.config, t, nullptr);
            if (auto* ct = std::get_if<ClangTidy>(&found)) {
                tidyExe = ct->exe;
                tidyMounts = std::move(ct->mounts);
            }
        } else {
            auto found = clangTidy(*req.config, t, image.get());
            if (auto* e = std::get_if<std::string>(&found)) {
                res.error = std::format("{}: {}", req.name, *e);
                return res;
            }
            auto& ct = std::get<ClangTidy>(found);
            tidyExe = ct.exe;
            tidyMounts = std::move(ct.mounts);
            id = ct.identity;
        }
        if (auto* d = std::get_if<ident::Digest>(&id)) inf.hosts.emplace_back(cxx::TidyPlaceholder, *d);
        else inf.store_hosts.emplace_back(cxx::TidyPlaceholder, std::get<ident::StorePathFile>(id));
    }
    for (const auto& name : req.env) {
        const std::size_t before = inf.env.size();
        if (req.env_values) {
            if (auto it = req.env_values->find(name); it != req.env_values->end()) inf.env.emplace_back(name, it->second);
        } else if (auto [v, set] = os::LookupEnv(name); set) {
            inf.env.emplace_back(name, v.str());
        }
        if (trace) trace->Note(KeptRead::Kind::variable, name, inf.env.size() > before ? ident::HashBytes(inf.env.back().second) : NoAnswer);
    }
    // A test job's sanitizer options (CXX-011 rule 5).
    for (const auto& kv : cxx::googletest::SanitizerEnvironment(cxx::googletest::SanitizersOf(job), req.config ? req.config->attrs.at("os").Plain() : std::string())) {
        inf.env.push_back(kv);
    }
    // The environment its dependencies export, with ${root} symbolic, and
    // the outputs ${root} stands for (DSL-016).
    for (const auto& x : req.exported_env) {
        std::string value;
        for (const auto& v : x.values) value += v.String() + "\n";
        inf.env.emplace_back("export " + x.instance + " " + x.name + " " + x.op, value);
        for (const auto& f : x.root_files) inf.generated.push_back(ident::GeneratedInput{req.producers.at(f.producer), f.text});
    }
    // With a gcc or clang toolchain from a task, its system libraries are
    // found in its toolchain artifact when the job is staged, and nowhere
    // else; the toolchain's identity covers them, so the fingerprint holds
    // only their names (DSL-040 rules 3 and 9).
    const bool syslibsInToolchain =
        req.task_toolchain && !image && t.spec.kind == req.task_toolchain->kind && (t.spec.kind == "gcc" || t.spec.kind == "clang");
    const ident::Digest inToolchain = ident::HashBytes("syslib in the toolchain artifact");
    // The system libraries it links, by the hash of the files they resolve
    // to (DSL-018).
    std::vector<std::string> syslibPaths;
    for (const auto& [name, libs] : req.syslibs) {
        for (const auto& lib : libs) {
            if (syslibsInToolchain) {
                inf.hosts.emplace_back("syslib." + name + "/" + lib, inToolchain);
                continue;
            }
            if (image) {
                // In the library directories of the image's toolchain, by
                // the image's digest and the file's path (SANDBOX-008).
                std::optional<std::string> file;
                for (const auto& d : t.spec.library_dirs) {
                    for (const char* ext : {".so", ".a"}) {
                        const std::string p = normal(filepath::Join(d, "lib" + lib + ext).str());
                        if (!file && isRegular(inside(image->fs, p))) file = p;
                    }
                    if (file) break;
                }
                if (!file && checkJob) {
                    inf.hosts.emplace_back("syslib." + name + "/" + lib, ident::HashBytes("no such library"));
                    continue;
                }
                if (!file) {
                    res.error = std::format("{}: the system library \"{}\" needs lib{}, which isn't in the image {} of its root task \"{}\"", req.name,
                                            name, lib, image->fs.digest, req.root->task);
                    return res;
                }
                inf.hosts.emplace_back("syslib." + name + "/" + lib, rootIdentity(*image, *file));
                continue;
            }
            auto file = syslibFile(t, lib);
            // A check's answer may be that the library isn't there: its
            // fingerprint covers that it resolves to none (CXX-019 rule 14).
            if (!file && checkJob) {
                inf.hosts.emplace_back("syslib." + name + "/" + lib, ident::HashBytes("no such library"));
                continue;
            }
            if (!file) {
                auto [hostName, herr] = os::Hostname();
                const std::string host = herr ? std::string("this machine") : hostName.str();
                res.error = std::format("{}: the system library \"{}\" needs lib{}, which isn't installed on {}", req.name, name, lib, host);
                return res;
            }
            auto id = identify(*file);
            if (!id) {
                res.error = std::format("{}: can't read {}", req.name, *file);
                return res;
            }
            if (auto* d = std::get_if<ident::Digest>(&*id)) inf.hosts.emplace_back("syslib." + name + "/" + lib, *d);
            else inf.store_hosts.emplace_back("syslib." + name + "/" + lib, std::get<ident::StorePathFile>(*id));
            if (trace) trace->Note(KeptRead::Kind::syslib, lib, answerOf(*id));
            syslibPaths.push_back(*file);
        }
    }
    // The system libraries described by a pkg-config module, resolved on
    // this machine (PKGCONFIG-002): a compile's fingerprint covers each
    // one's name, version and cflags, and the files of the include
    // directories they name that aren't the toolchain's; a link's its libs
    // and the files its -l names resolve to; the jobs of rule.cmake and
    // rule.meson both.
    const bool pkgconfigJob = RunsPkgConfig(job.kind);
    // A job that resolves its task's libraries from its installed modules
    // searches the modules of its system libraries too (CMAKE-001,
    // MESON-001), like a job that runs Jolt's pkg-config.
    const bool resolvesLibraries = ResolvesLibraries(job);
    // A check's compile gets the cflags of the system libraries it
    // requires, and one that links their libs, after its own arguments
    // (CXX-019 rule 2).
    const bool checkLinks = checkJob && job.fields.contains("links") && job.fields.at("links").Plain() == "true";
    const bool moduleCflags =
        job.kind == "cxx.compile" || job.kind == "cxx.scan" || job.kind == "cxx.pch" || tidyJob || pkgconfigJob || resolvesLibraries || checkJob;
    const bool moduleLibs = job.kind == "cxx.link" || pkgconfigJob || resolvesLibraries || checkLinks;
    std::vector<std::shared_ptr<const SyslibModule>> modules;  // for the job's pkg-config
    std::vector<std::string> moduleDirs;                       // the directories they name, which the job may read
    // Added to a compile's or a link's command: a compile's -D, -U and -I
    // of every module, then their other cflags, before its flags (CXX-002
    // rule 5); a link's libs after its own, in its link group (CXX-004
    // rule 14).
    std::vector<std::string> moduleFlags, moduleOtherCflags;
    std::vector<std::pair<std::string, std::string>> toolchainModules;  // resolved when staged (DSL-040)
    for (const auto& [name, module] : req.syslib_modules) {
        if (!moduleCflags && !moduleLibs) break;
        if (syslibsInToolchain) {
            if (moduleCflags) inf.hosts.emplace_back("syslib." + name + " pkgconfig " + module, inToolchain);
            if (moduleLibs) inf.hosts.emplace_back("syslib." + name + " pkgconfig libs " + module, inToolchain);
            toolchainModules.emplace_back(name, module);
            continue;
        }
        // What pkg-config answers isn't in a task instance's record yet
        // (IDENT-005 rule 7).
        if (trace) trace->Unsupported("a pkg-config module");
        // Inside an image, found there, with paths inside it (SANDBOX-008).
        auto found = syslibModule(t, module, image.get());
        if (auto* e = std::get_if<std::string>(&found); e && image) {
            res.error = *e == pkgconfig::NotFound(module)
                            ? std::format("{}: the system library \"{}\" needs the pkg-config module \"{}\", which isn't in the image {} of its root task "
                                          "\"{}\": {}",
                                          req.name, name, module, image->fs.digest, req.root->task, *e)
                            : std::format("{}: the pkg-config module \"{}\" of the system library \"{}\" in the image {} of its root task \"{}\": {}",
                                          req.name, module, name, image->fs.digest, req.root->task, *e);
            return res;
        }
        if (auto* e = std::get_if<std::string>(&found)) {
            res.error = *e == pkgconfig::NotFound(module)
                            ? std::format("{}: the system library \"{}\" needs the pkg-config module \"{}\", which isn't installed on {}: {}", req.name, name,
                                          module, machineName(), *e)
                            : std::format("{}: the pkg-config module \"{}\" of the system library \"{}\" on {}: {}", req.name, module, name, machineName(), *e);
            return res;
        }
        const auto& m = std::get<std::shared_ptr<const SyslibModule>>(found);
        modules.push_back(m);
        if (moduleCflags) {
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("pkgconfig-cflags");
            e.String(m->resolved.module);
            e.String(m->resolved.version);
            e.List(m->resolved.cflags.size());
            for (const auto& f : m->resolved.cflags) e.String(f);
            inf.hosts.emplace_back("syslib." + name + " pkgconfig " + module, h.Final());
            for (const auto& d : m->include_dirs) {
                moduleDirs.push_back(d);
                bool toolchains = std::any_of(t.spec.include_dirs.begin(), t.spec.include_dirs.end(),
                                              [&](const std::string& x) { return normal(x) == d; });
                if (!toolchains) {
                    // Inside the build's Nix environment by store path (DIST-005).
                    std::string iname = "syslib." + name + " include " + d;
                    // Inside an image by its digest and the directory's path (SANDBOX-008).
                    if (image) inf.hosts.emplace_back(iname, rootIdentity(*image, d));
                    else if (auto in = nix_ ? nix_->Identify(d) : std::nullopt) inf.store_hosts.emplace_back(iname, *in);
                    else inf.hosts.emplace_back(iname, includeDir(d));
                }
            }
            if (!pkgconfigJob && !resolvesLibraries) {
                const auto& cf = m->resolved.cflags;
                for (std::size_t k = 0; k < cf.size(); ++k) {
                    const bool own = cf[k].starts_with("-I") || cf[k].starts_with("-D") || cf[k].starts_with("-U");
                    auto& to = own ? moduleFlags : moduleOtherCflags;
                    to.push_back(cf[k]);
                    if (own && cf[k].size() == 2 && k + 1 < cf.size()) to.push_back(cf[++k]);  // -I <dir>
                }
            }
        }
        if (moduleLibs) {
            ident::Hasher h;
            ident::Encoder e(h);
            e.Field("pkgconfig-libs");
            e.String(m->resolved.module);
            e.List(m->resolved.libs.size());
            for (const auto& f : m->resolved.libs) e.String(f);
            inf.hosts.emplace_back("syslib." + name + " pkgconfig libs " + module, h.Final());
            for (const auto& d : m->lib_dirs) moduleDirs.push_back(d);
            // Each -l: in the module's library directories, or the toolchain's.
            for (const auto& f : m->resolved.libs) {
                if (!f.starts_with("-l") || f.size() <= 2) continue;
                std::string lib = f.substr(2);
                std::optional<std::string> file;
                if (image) {
                    // In the image, in the module's library directories or
                    // its toolchain's, by the image's digest and the file's
                    // path (SANDBOX-008).
                    std::vector<std::string> dirs = m->lib_dirs;
                    dirs.insert(dirs.end(), t.spec.library_dirs.begin(), t.spec.library_dirs.end());
                    for (const auto& d : dirs) {
                        for (const char* ext : {".so", ".a"}) {
                            const std::string p = normal(filepath::Join(d, "lib" + lib + ext).str());
                            if (!file && isRegular(inside(image->fs, p))) file = p;
                        }
                        if (file) break;
                    }
                    if (!file) {
                        res.error = std::format("{}: the system library \"{}\" needs lib{} of the pkg-config module \"{}\", which isn't in the image {} of "
                                                "its root task \"{}\"",
                                                req.name, name, lib, module, image->fs.digest, req.root->task);
                        return res;
                    }
                    inf.hosts.emplace_back("syslib." + name + "/" + lib, rootIdentity(*image, *file));
                    continue;
                }
                for (const auto& d : m->lib_dirs) {
                    for (const char* ext : {".so", ".a"}) {
                        if (!file && isRegular(slash(d, "lib" + lib + ext))) file = slash(d, "lib" + lib + ext);
                    }
                    if (file) break;
                }
                if (!file) file = syslibFile(t, lib);
                if (!file) {
                    res.error = std::format("{}: the system library \"{}\" needs lib{} of the pkg-config module \"{}\", which isn't installed on {}", req.name,
                                            name, lib, module, machineName());
                    return res;
                }
                auto id = identify(*file);
                if (!id) {
                    res.error = std::format("{}: can't read {}", req.name, *file);
                    return res;
                }
                if (auto* d = std::get_if<ident::Digest>(&*id)) inf.hosts.emplace_back("syslib." + name + "/" + lib, *d);
                else inf.store_hosts.emplace_back("syslib." + name + "/" + lib, std::get<ident::StorePathFile>(*id));
                syslibPaths.push_back(*file);
            }
            if (!pkgconfigJob && !resolvesLibraries) moduleFlags.insert(moduleFlags.end(), m->resolved.libs.begin(), m->resolved.libs.end());
        }
    }
    for (const auto& [name, tf] : req.tools) {
        ident::ToolInfluence ti;
        ti.name = name;
        if (tf.program) ti.program = tf.program->text;
        for (const auto& [prog, v] : tf.programs) ti.programs.emplace_back(prog, v.text);
        for (const auto& f : tf.files) {
            if (!f.producer.empty()) {
                ti.generated.push_back(ident::GeneratedInput{req.producers.at(f.producer), f.text});
                continue;
            }
            auto id = ident::IdentifyFile(root, f.text, &index_);
            if (auto* e = std::get_if<std::string>(&id)) {
                res.error = std::format("{}: the tool {}: {}", req.name, name, *e);
                return res;
            }
            ti.files.push_back(std::get<ident::FileId>(id));
        }
        inf.tools.push_back(std::move(ti));
    }
    auto toArg = [&](const dsl::Value& a) {
        ident::Arg arg;
        for (const auto& s : a.segments) {
            switch (s.kind) {
            case dsl::Segment::Kind::text: arg.push_back({ident::ArgPart::Kind::text, s.text, {}}); break;
            case dsl::Segment::Kind::placeholder: arg.push_back({ident::ArgPart::Kind::placeholder, s.text, {}}); break;
            case dsl::Segment::Kind::path:
                if (s.producer.empty()) arg.push_back({ident::ArgPart::Kind::path, s.text, {}});
                else arg.push_back({ident::ArgPart::Kind::generated, s.text, req.producers.at(s.producer)});
                break;
            }
        }
        return arg;
    };
    for (const auto& a : runArgs) inf.run.push_back(toArg(a));
    // A check's function, language and arguments, which say how its answer
    // is read from what its command gives, with the version of that
    // reading (CXX-019 rule 14).
    if (checkJob) {
        auto field = [&](const char* n) { return job.fields.contains(n) ? job.fields.at(n).Plain() : std::string(); };
        ident::Arg arg{{ident::ArgPart::Kind::text, CheckMarker + std::format("1 {} {}", field("language"), field("function")), {}}};
        if (auto it = job.fields.find("args"); it != job.fields.end()) {
            for (const auto& v : it->second.items) arg.push_back({ident::ArgPart::Kind::text, v.Plain(), {}});
        }
        inf.run.push_back(std::move(arg));
    }
    // A command of several steps: where each step starts (CMAKE-001).
    for (const auto& [name, count] : job.steps) {
        inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, StepMarker + std::format("{} {}", name, count), {}}});
    }
    // The files written before it runs, line by line like arguments: a
    // module mapper, whose BMIs count by their producers' fingerprints
    // (CXX-006).
    for (const auto& [name, lines] : job.files) {
        inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, FileMarker + std::format("{} {}", name, lines.size()), {}}});
        for (const auto& l : lines) inf.run.push_back(toArg(l));
    }
    // A plain job's depfile, after them (IDENT-002).
    if (depfileJob) inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, DepfileMarker + job.depfile, {}}});
    // The links an edge job makes after its command, by path and target
    // (MESON-002 rule 17).
    if (auto it = job.fields.find("links"); edge && it != job.fields.end()) {
        for (const auto& v : it->second.items) inf.run.push_back(ident::Arg{{ident::ArgPart::Kind::text, LinkMarker + v.Plain(), {}}});
    }
    inf.outputs = job.outputs;
    inf.caps = job.caps;  // SANDBOX-004
    inf.salt = req.salt;
    inf.taint = req.taint;
    // A fingerprint kept under the key of every influence as found now,
    // its candidate headers as one hash (IDENT-004 rules 2 and 4).
    std::shared_ptr<KeptGroup> keptOf;
    std::optional<ident::Digest> keptKey;
    std::optional<ident::Digest> keptFound;
    if (keptCandidates) {
        ident::JobInfluences k = createdByContent(inf, createdBy, creatingFiles, req);
        k.hosts.emplace_back("candidate headers", *keptCandidates);
        keptKey = ident::Fingerprint(k);
        keptOf = keptGroup(req.instance.empty() ? req.task : req.instance);
        std::optional<KeptFingerprint> kept;
        {
            std::lock_guard lock(keptOf->mu);
            if (auto j = keptOf->jobs.find(req.name); j != keptOf->jobs.end()) {
                auto& of = j->second;
                auto it = std::find_if(of.begin(), of.end(), [&](const auto& e) { return e.first == *keptKey; });
                if (it != of.end()) {
                    kept = it->second;
                    // The most recently used now (rule 9).
                    if (it != of.begin()) {
                        std::rotate(of.begin(), it, it + 1);
                        keptOf->dirty = true;
                    }
                }
            }
        }
        // Without its artifact, the lookup of IDENT-002 (rule 5).
        if (kept && cache_.Contains(ident::Hex(kept->fingerprint))) {
            if (!checkKeptFps_) {
                // Its artifact and the include record it came from are
                // used (rule 6): marked so by FinishKeptFingerprints, not
                // while the jobs that read this one wait for its lookup.
                {
                    std::lock_guard lock(keptGroupsMu_);
                    keptUses_.push_back(KeptUse{keptOf, req.name, *keptKey, *kept});
                }
                debug(std::format("lookup {}: kept fingerprint {}: hit", req.name, ident::Hex(kept->fingerprint)));
                res.fingerprint = kept->fingerprint;
                res.hit = true;
                return res;
            }
            keptFound = kept->fingerprint;
        } else if (kept) {
            debug(std::format("lookup {}: kept fingerprint {}: its artifact isn't in the local cache", req.name, ident::Hex(kept->fingerprint)));
        } else {
            debug(std::format("lookup {}: no fingerprint is kept under its key", req.name));
        }
        if (!addCandidates(laterValues, laterList ? &*laterList : nullptr, true)) return res;
    }
    // Keeps the fingerprint an include record gave (rule 1).
    auto keepFingerprint = [&](const ident::Digest& base, const cache::LocalCache::IncludeRecord& sorted, const ident::Digest& fingerprint) {
        if (!keptKey) return;
        KeptFingerprint k;
        k.base = base;
        k.fingerprint = fingerprint;
        k.record = cache::IncludeRecordId(sorted);
        auto mark = cache_.IncludeRecordsMark(ident::Hex(base));
        if (!mark) return;
        k.mark = *mark;
        std::lock_guard lock(keptOf->mu);
        auto& of = keptOf->jobs[req.name];
        std::erase_if(of, [&](const auto& e) { return e.first == *keptKey; });
        of.emplace(of.begin(), *keptKey, k);
        if (of.size() > MostKeptFingerprints) of.resize(MostKeptFingerprints);
        keptOf->dirty = true;
    };
    res.fingerprint = ident::Fingerprint(createdByContent(inf, createdBy, creatingFiles, req));
    std::string fp = ident::Hex(res.fingerprint);
    const ident::Digest base = res.fingerprint;
    if (req.inspect || req.describe) {
        res.influences = inf;
        if (compile) res.base = base;
    }
    // A compile's version covers every candidate header, as IDENT-001
    // covers every input (SBOM-001 rule 4): a workspace file by its
    // content, a generated one by its producer's fingerprint and path.
    if (req.version && compile && !candidateValues.empty()) {
        std::vector<ident::ReadHeader> all;
        candidateValues.Each([&](std::size_t, const dsl::Value& in) {
            if (in.producer.empty()) {
                auto h = index_.Hash(slash(root, in.text));
                all.push_back(ident::ReadHeader{in.text, h ? *h : ident::Digest{}});
            } else {
                all.push_back(ident::ReadHeader{in.producer + ":" + in.text, ident::HashBytes(ident::Hex(req.producers.at(in.producer)) + ":" + in.text)});
            }
            return true;
        });
        res.fingerprint = ident::CompileFingerprint(base, std::move(all));
    }
    // A job sent to the cluster is described by its influences and, for a
    // compile, its base fingerprint (DIST-001, IDENT-002).
    if (req.describe) return res;

    // ---- the lookup (ENGINE-004). A compile's fingerprint comes from the
    // first include record whose headers all have their content now; with
    // none, it is known only once the compile has run (IDENT-002).
    // A candidate header's content now, by its key; nothing if it isn't
    // one.
    // A rule.ninja compile's header outside its candidates, by its key: a
    // workspace file, as one reached through ../, or a file of the
    // artifact of the job that generates its build file or of a
    // dependency (NINJA-001 rule 9).
    std::map<std::string, std::map<std::string, ident::Digest>> artifactsNow;  // producer -> its files
    auto elsewhereNow = [&](const std::string& key) -> std::optional<ident::Digest> {
        for (const auto& [producer, pfp] : req.producers) {
            if (!key.starts_with(producer + ":")) continue;
            auto it = artifactsNow.find(producer);
            if (it == artifactsNow.end()) {
                it = artifactsNow.emplace(producer, std::map<std::string, ident::Digest>()).first;
                if (auto a = cache_.Read(ident::Hex(pfp), !req.inspect); auto* art = std::get_if<cache::Artifact>(&a)) {
                    for (const auto& f : art->files) {
                        if (!f.IsDirectory() && !f.IsLink()) it->second.emplace(f.path, cache::ContentDigest(f));
                    }
                }
            }
            auto f = it->second.find(key.substr(producer.size() + 1));
            if (f == it->second.end()) return std::nullopt;
            return f->second;
        }
        if (key.empty() || filepath::IsAbs(key) || outside(key)) return std::nullopt;
        return index_.Hash(slash(root, key));
    };
    auto contentNow = [&](const std::string& key) -> std::optional<ident::Digest> {
        if (edgeCandidates) {
            auto it = edgeCandidates->files.find(key);
            if (it == edgeCandidates->files.end()) return ninjaJob ? elsewhereNow(key) : std::nullopt;
            if (auto* d = std::get_if<ident::Digest>(&it->second)) return *d;
            return index_.Hash(std::get<std::string>(it->second));
        }
        if (!candidateKeys) return std::nullopt;
        const auto at = candidateKeys->Find(key);
        if (!at) return std::nullopt;
        const std::uint32_t k = *at;
        const dsl::Value& in = candidateValues[k];
        if (!in.producer.empty()) return generatedNow.at(k);
        return index_.Hash(slash(root, in.text));
    };
    // jolt compdb neither looks a compile up nor runs it (IDE-002 rule 4).
    if (compile && !req.compdb) {
        std::optional<cache::LocalCache::IncludeRecord> matched;
        for (const auto& rec : cache_.IncludeRecords(fp)) {
            bool all = true;
            for (const auto& h : rec) {
                if (contentNow(h.path) != std::optional(h.hash)) {
                    all = false;
                    break;
                }
            }
            if (all) {
                matched = rec;
                break;
            }
        }
        // Then the shared cache's (IDENT-002).
        if (!matched && !req.inspect && shared_.get) {
            for (const auto& [id, headers] : shared_.get(base)) {
                bool all = true;
                for (const auto& h : headers) {
                    if (contentNow(h.path) != std::optional(h.hash)) {
                        all = false;
                        break;
                    }
                }
                if (!all) continue;
                matched = headers;
                if (shared_.matched) shared_.matched(ident::CompileFingerprint(base, headers), base, id);
                break;
            }
        }
        if (matched) {
            if (req.inspect) res.include_record = *matched;
            else cache_.MatchedIncludeRecord(fp, *matched);
            if (!req.inspect) {
                // By the hash that identifies it and how many headers it
                // lists, not the headers, which jolt inspect -vv shows
                // (ENGINE-006 rule 5, ENGINE-009).
                auto sorted = *matched;
                std::sort(sorted.begin(), sorted.end(), [](const ident::ReadHeader& a, const ident::ReadHeader& b) { return a.path < b.path; });
                debug(std::format("lookup {}: include record {} matched: {} header{}", req.name, ident::Hex(cache::IncludeRecordId(sorted)),
                                  sorted.size(), sorted.size() == 1 ? "" : "s"));
            }
            res.fingerprint = ident::CompileFingerprint(base, *matched);
            fp = ident::Hex(res.fingerprint);
            if (keptKey) {
                // With JOLT_CHECK_KEPT=1, the kept one is this one (rule 11).
                if (keptFound && *keptFound != res.fingerprint) {
                    res.error = std::format("{}: JOLT_CHECK_KEPT: its kept fingerprint is {}, and the fingerprint computed for it is {}", req.name,
                                            ident::Hex(*keptFound), fp);
                    return res;
                }
                if (!keptFound) {
                    auto sorted = *matched;
                    std::sort(sorted.begin(), sorted.end(), [](const ident::ReadHeader& a, const ident::ReadHeader& b) { return a.path < b.path; });
                    keepFingerprint(base, sorted, res.fingerprint);
                }
            }
        } else if (req.lookup_only) {
            if (!req.inspect) debug(std::format("lookup {}: base fingerprint {}: no include record matches; known once it has run", req.name, fp));
            res.unknown = true;
            return res;
        }
    }
    // After a failure, it runs without a lookup (ENGINE-018 rule 5).
    if (!req.compdb && !req.after_failure && (req.inspect ? cache_.Contains(fp) : cache_.Has(fp))) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    // ---- staging and execution (ENGINE-005, SANDBOX-001)
    sandbox::Spec spec;
    spec.cancel = req.cancel;
    // The machine's network instead of the private loopback (SANDBOX-004).
    spec.network = std::find(job.caps.begin(), job.caps.end(), "network") != job.caps.end();
    // No violation listener, so that the sandboxes it starts detect their
    // own violations (SANDBOX-009).
    // Checked for violations in a build that audits, and never with
    // caps.sandbox (SANDBOX-011, SANDBOX-009).
    spec.detect = req.audit.value_or(audit_) && std::find(job.caps.begin(), job.caps.end(), "sandbox") == job.caps.end();
    // The machine's /dev/kvm, devices and secrets the job's other
    // capabilities grant it, or an error before its command runs
    // (SANDBOX-005, SANDBOX-006, SANDBOX-007).
    Machine fallback;
    if (!machine_) fallback.name = machineName();
    const Machine& machine = machine_ ? *machine_ : fallback;
    std::vector<std::string> devices;            // to hold, one job at a time (SANDBOX-006)
    std::vector<std::pair<std::string, std::string>> secrets;  // name, value (SANDBOX-007)
    // The emulators binfmt_misc runs other architectures' programs with: a
    // program one registered without the F flag runs fails the job unless
    // caps.emulation puts it in its sandbox (SANDBOX-010).
    // With F registrations only, there is nothing to tell, and the
    // supervisor reads no program's first bytes.
    const std::vector<sandbox::Emulator> emulators = sandbox::Emulators(machine.binfmt_dir);
    if (std::any_of(emulators.begin(), emulators.end(), [](const auto& e) { return !e.fixed; })) spec.emulators = emulators;
    for (const auto& cap : job.caps) {
        if (cap == "emulation") {
            if (emulators.empty()) {
                res.error = std::format("{}: caps.emulation: no emulator is registered with binfmt_misc on the machine {} ({} has no enabled "
                                        "registration)",
                                        req.name, machine.name, machine.binfmt_dir);
                return res;
            }
            // Each interpreter at its path, its links followed (the
            // sandbox shows a link as a link), and the loader and
            // libraries of a dynamically linked one; none are inputs.
            std::set<std::string> shown;
            for (const auto& e : emulators) {
                std::vector<std::string> files = {e.interpreter};
                if (exists(e.interpreter)) {
                    for (auto& lib : sharedLibraries(e.interpreter)) files.push_back(std::move(lib));
                }
                for (const auto& f : files) {
                    if (exists(f) && shown.insert(f).second) spec.mounts.push_back(sandbox::Mount{f, false});
                }
            }
        } else if (cap == "kvm") {
            if (!OffersKvm(machine)) {
                res.error = std::format("{}: caps.kvm: the machine {} has no usable {}: it doesn't exist, or the user that runs Jolt can't read and "
                                        "write it",
                                        req.name, machine.name, machine.kvm);
                return res;
            }
            spec.mounts.push_back(sandbox::Mount{machine.kvm, true});
        } else if (cap.starts_with("device.")) {
            const std::string name = cap.substr(7);
            auto it = machine.devices.find(name);
            if (it == machine.devices.end()) {
                res.error = std::format("{}: caps.{}: the machine {} declares no device {}", req.name, cap, machine.name, name);
                return res;
            }
            if (!exists(it->second)) {
                res.error = std::format("{}: caps.{}: the device {}'s path {} doesn't exist on the machine {}", req.name, cap, name,
                                        it->second, machine.name);
                return res;
            }
            spec.mounts.push_back(sandbox::Mount{it->second, true});
            devices.push_back(it->second);
        } else if (cap.starts_with("secret.")) {
            const std::string name = cap.substr(7);
            SecretValue v = LookUpSecret(machine, name);
            if (!v.value) {
                res.error = std::format("{}: caps.{}: {}", req.name, cap, v.error);
                return res;
            }
            secrets.emplace_back(name, std::move(*v.value));
        }
    }
    std::vector<std::string> secretValues;
    for (const auto& [name, value] : secrets) secretValues.push_back(value);

    // Its devices, one job at a time on the machine, before its CPUs: a job
    // waits for a device in use without holding CPUs (SANDBOX-006,
    // ENGINE-005).
    // A job cancelled while it waits, for a device or its CPUs, is never
    // staged (ENGINE-003).
    auto abandoned = [&] { return (req.cancel && req.cancel->Stopped()) || (req.abandon && req.abandon()); };
    std::vector<DeviceLock> held;
    if (req.compdb) devices.clear();  // nothing runs (IDE-002)
    // It waits for a device without its turn: the jobs behind it needn't
    // wait for the device too.
    if (!devices.empty()) turn.Leave();
    for (const auto& d : devices) {
        auto lock = DeviceLock::Acquire(machine.device_locks_dir.empty() ? DefaultDeviceLocksDir() : machine.device_locks_dir, d, abandoned);
        if (auto* e = std::get_if<std::string>(&lock)) {
            if (abandoned()) {
                res.cancelled = true;
                return res;
            }
            res.error = std::format("{}: {}", req.name, *e);
            return res;
        }
        held.push_back(std::move(std::get<DeviceLock>(lock)));
    }

    // The CPUs it runs on, machine-wide (ENGINE-005): as many as it declares
    // (DSL-014), at most the CPU limit and the build's -j, or the slots it
    // gets of the jobserver; before its staging directory is made, so that
    // only the jobs that have their CPUs are staged at once. Waiting for
    // them isn't staging: the job is ready until it has them (ENGINE-003),
    // and a stop that cancels it ends the wait at once (rule 14).
    const auto stagedBefore = std::chrono::steady_clock::now() - stagingStarted;
    if (staging) staging->Pause();
    // A test waits for the tests of its instance it may not run beside
    // (CMAKE-003 rule 5, MESON-003 rule 5), before it takes CPUs.
    TestLocks testLocks;
    if (testJob && !req.compdb) {
        turn.Leave();  // nor for a test with its turn
        const std::string marker = " " + job.kind + " ";
        const auto at = req.name.find(marker);
        lockTest(testLocks, at == std::string::npos ? req.name : req.name.substr(0, at), cmake::testrun::ExclusionOf(job));
    }
    // Ready since it asked for its turn, if it has it still (rule 18).
    const std::optional<std::chrono::steady_clock::time_point> readySince = turn ? std::optional(turn.Asked()) : std::nullopt;
    // jolt compdb's compiles take none: nothing runs (IDE-002).
    CpuGrant grant = req.compdb ? CpuGrant()
                                : AcquireCpus(cpus_, build_cpus_.get(), req.job ? req.job->resources.cpus : 1, std::chrono::seconds(60),
                                              jobserver_.get(), abandoned, readySince);
    turn.Leave();
    CpusToCaller toCaller{req, grant};  // ENGINE-003 rule 8
    CpusCounted counted = countCpus(req, grant);  // DIST-001 rule 26
    const auto cpusGranted = std::chrono::steady_clock::now();
    if (staging) staging->Resume();
    if (abandoned()) {
        res.cancelled = true;
        return res;
    }

    // The candidate headers' contents, which the include record of the
    // compile that runs lists, and the workspace files among them, which
    // its sandbox lets it read (IDENT-002): gathered once it has its CPUs,
    // as its staging is, so that a ready job that waits for them holds
    // none of them (ENGINE-005). Thousands of compiles may wait at once,
    // each with thousands of candidate headers.
    const StagingJob stagingJob;
    candidates.reserve(candidateValues.size());
    const bool candidatesRead = candidateValues.Each([&](std::size_t k, const dsl::Value& in) {
        Candidate c;
        c.value = &in;
        if (in.producer.empty()) {
            c.key = in.text;
            auto h = index_.Hash(slash(root, in.text));
            if (!h) {
                res.error = std::format("{}:{}:{}: the {} {} can't be read", job.file, job.pos.line, job.pos.col, depfileJob ? "candidate" : "header",
                                        in.text);
                return false;
            }
            c.hash = *h;
            candidateFiles.push_back(slash(root, in.text));
        } else {
            c.key = in.producer + ":" + in.text;
            c.hash = generatedNow.at(static_cast<std::uint32_t>(k));
        }
        candidates.push_back(std::move(c));
        return true;
    });
    if (!candidatesRead) return res;

    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp", "home", "deps", "tools", "scratch"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    // Held while the job runs, and removed when it ends (CACHE-001).
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    // The job sees its staging directory's out, tmp, home, deps and tools
    // at /jolt/<name>, fixed paths that are the same on every machine and
    // name neither the user nor the local cache (SANDBOX-001 rule 18):
    // inJob gives the paths in a text as the job sees them, fromJob a path
    // the job names as it is on this machine. Not when this Jolt runs in a
    // job of another Jolt's, whose own directories are below /jolt, with
    // the workspace or the local cache there, as Jolt's own tests do in
    // jolt.verify (SANDBOX-009): the job's /jolt would hide them, so it
    // sees its directories at their real paths.
    auto belowJobDir = [](const std::string& p) {
        const std::string c = filepath::Clean(p).str();
        return c == JobDir || c.starts_with(std::string(JobDir) + "/");
    };
    // On macOS and Windows a job sees its own directories at their real
    // paths (SANDBOX-001 rule 18).
#if defined(__linux__)
    const bool atFixed = !belowJobDir(root_) && !belowJobDir(cache_.Dir()) && !belowJobDir(stage);
#else
    (void)belowJobDir;
    const bool atFixed = false;
#endif
    auto inJob = [&](std::string s) { return atFixed ? ReplacePrefixPaths(std::move(s), stage, JobDir) : s; };
    auto fromJob = [&](const std::string& p) {
        if (atFixed && (p == JobDir || p.starts_with(std::string(JobDir) + "/"))) {
            const std::string rest = p.substr(std::strlen(JobDir));
            for (const char* d : {"/out", "/tmp", "/home", "/deps", "/tools"}) {
                if (rest == d || rest.starts_with(std::string(d) + "/")) return stage + rest;
            }
        }
        return p;
    };
    // With jolt compdb, what is staged other than views, at its path in the
    // staging directory, to place below .jolt/compdb (IDE-002 rule 6).
    std::vector<CompdbPlacement> compdbStaged;
    std::set<std::string, PathLess> mounts;
    std::vector<sandbox::Mount> fixed;  // shown at fixed paths (CMAKE-002)
    // A rule.ninja job's source files shown in its build directory, by
    // their paths in it (NINJA-001).
    std::vector<std::string> ninjaShown;
    // The workspace files it reads, its inputs and its candidate headers:
    // a directory that holds nothing but files of them is shown whole, one
    // mount for it and none for each of its files, which a job with the
    // headers of every task it requires has thousands of.
    // Its inputs and its candidates each on their own: the compiles of a
    // task have the same candidates, and share what is found for them.
    struct WholeSet {
        std::vector<std::string> files;
        std::shared_ptr<const WholeDirPlan> plan;  // none where dependencies aren't shown as views
    };
    std::array<WholeSet, 2> wholeSets;
    if (!native) {
        wholeSets[0].files.reserve(inf.inputs.size());
        for (const auto& in : inf.inputs) wholeSets[0].files.push_back(slash(root, in.path));
    }
    wholeSets[1].files = std::move(candidateFiles);
    candidateFiles.clear();
    for (auto& ws : wholeSets) {
        if (ViewsDependencies() && !ws.files.empty()) {
            ws.plan = wholeDirs_.Plan(root, ws.files);
            // A directory that changed since the build listed it, which a
            // file was added to, say: listed again, so that the job sees
            // no file but those it reads.
            if (WholeDirs::Changed(*ws.plan)) {
                wholeDirs_.Forget(*ws.plan);
                ws.plan = wholeDirs_.Plan(root, ws.files);
            }
        }
        for (std::size_t i = 0; i < ws.files.size(); ++i) {
            if (!ws.plan || ws.plan->dir_of[i] < 0) mounts.insert(ws.files[i]);
        }
        if (ws.plan) {
            for (const auto& d : ws.plan->dirs) mounts.insert(d.path);
        }
    }
    if (native && ninjaJob) {
        // rule.ninja's jobs (NINJA-001): the workspace or artifact that
        // holds the build directory mirrored below /jolt/ninja, a path the
        // same on every machine (rule 10), so that a ../ path from the
        // build directory names there what it names where the build
        // directory is (rules 3 and 6). The build directory writable, where
        // the job writes its outputs and finds those of the edges it reads;
        // its source files shown read-only at their places, in it and
        // beside it; a workspace file the job reads also at its own path,
        // where a command may name it (rule 6). All of them for a job with a
        // depfile, whose candidates they are, with the whole workspace
        // that holds its build directory (rule 9), and for the opaque job
        // (rule 13).
        namespace native = cmake::native;
        if (!srcdir) {
            res.error = std::format("{}: the job has no srcdir", req.name);
            return res;
        }
        const std::string build = slash(slash(stage, "out"), "build");
        os::MkdirAll(build, 0777);
        auto reserved = [&](const std::string& p) {
            for (const std::string& d : {std::string(native::SourceDir), std::string(native::BuildDir), std::string(native::DepsDir), slash(JobDir, "out"),
                                        slash(JobDir, "tmp"), slash(JobDir, "home"), slash(JobDir, "deps"), slash(JobDir, "tools")}) {
                if (p == d || p.starts_with(d + "/")) return true;
            }
            return false;
        };
        const std::string base = srcdir->text == "." ? std::string() : srcdir->text;
        const std::string hex = srcdir->producer.empty() ? std::string() : ident::Hex(req.producers.at(srcdir->producer));
        std::set<std::string> listed;  // the sources' paths, each once
        std::vector<std::pair<dsl::Value, bool>> sources;  // a source, and whether the job reads it by name
        auto addSource = [&](const dsl::Value& v, bool named) {
            if (!listed.insert(v.text).second) return;
            sources.emplace_back(v, named);
        };
        // The files of dependencies' artifacts it reads, where it sees
        // them staged (rule 6).
        std::vector<dsl::Value> depInputs;
        if (auto it = job.fields.find("dependencies"); it != job.fields.end()) depInputs = it->second.items;
        auto isDependency = [&](const dsl::Value& in) {
            return std::any_of(depInputs.begin(), depInputs.end(), [&](const dsl::Value& d) { return d.producer == in.producer && d.text == in.text; });
        };
        for (const auto& in : job.inputs) {
            if (isDependency(in)) continue;
            if (in.producer.empty() || in.producer == srcdir->producer) {
                if (in.producer == srcdir->producer && !in.producer.empty() && (in.text == srcdir->text || in.text.ends_with("/"))) continue;
                addSource(in, true);
            }
        }
        // A compile's headers may be anywhere in the tree the build file's
        // relative paths reach, whose files are its candidates (rule 9):
        // a workspace tree's entries, but .jolt, shown whole, under the
        // build directory, which hides its own entry there. Nothing outside
        // that tree is shown but what the job names. The entries are shown
        // at their own paths too, where an absolute path names them.
        std::set<std::string> wholeShown;  // the tree's entries shown whole
        const std::string treeText = ninjaTree ? (ninjaTree->text == "." ? std::string() : ninjaTree->text) : base;
        if (depfileEdge && srcdir->producer.empty() && ninjaTree) {
            const bool beyond = ninjaTree->text != srcdir->text;  // the build directory's own are shown below
            auto [list, lerr] = os::ReadDir(normal(slash(root, ninjaTree->text)));
            for (const auto& e : list) {
                const std::string name = e->Name().str();
                if (name == ".jolt") continue;
                const std::string rel = treeText.empty() ? name : slash(treeText, name);
                if (beyond) {
                    fixed.push_back(sandbox::Mount{slash(root, rel), false, ninja::JobPath(rel)});
                    wholeShown.insert(ninja::JobPath(rel));
                }
                // Also at its own path, where a command may name it, as
                // -I/<workspace>/lib/include (rules 6 and 9).
                if (!reserved(normal(slash(root, rel)))) mounts.insert(slash(root, rel));
            }
        }
        fixed.push_back(sandbox::Mount{build, true, ninjaBuild});
        if (depfileEdge && edgeCandidates) {
            for (const auto& [key, _] : edgeCandidates->files) {
                if (srcdir->producer.empty()) addSource(dsl::Value::Path(key), false);
                else if (key.starts_with(srcdir->producer + ":")) addSource(dsl::Value::Generated(srcdir->producer, key.substr(srcdir->producer.size() + 1)), false);
            }
            if (!srcdir->producer.empty()) {
                if (auto a = cache_.Read(hex); auto* art = std::get_if<cache::Artifact>(&a)) {
                    for (const auto& f : art->files) {
                        if (!f.IsDirectory() && f.path.starts_with(treeText)) addSource(dsl::Value::Generated(srcdir->producer, f.path), false);
                    }
                }
            }
        }
        if (job.kind == "ninja" && !srcdir->producer.empty()) {
            // The opaque job's: every file of the build directory.
            auto a = cache_.Read(hex);
            if (auto* art = std::get_if<cache::Artifact>(&a)) {
                for (const auto& f : art->files) {
                    if (f.path.starts_with(srcdir->text) && !f.IsDirectory()) addSource(dsl::Value::Generated(srcdir->producer, f.path), false);
                }
            }
        }
        for (const auto& [v, named] : sources) {
            std::string host;
            if (v.producer.empty()) {
                host = slash(root, v.text);
                // Where a command may name it (rule 6).
                if (named && !reserved(normal(host))) mounts.insert(host);
            } else if (ViewsDependencies()) {
                if (auto e = cache_.Check(hex, v.text)) {
                    res.error = *e;
                    return res;
                }
                host = slash(cache_.FilesDir(hex), v.text);
            } else {
                host = slash(slash(stage, "src"), v.text);
                if (auto e = cache_.ExtractFile(hex, v.text, host)) {
                    res.error = *e;
                    return res;
                }
            }
            const std::string at = ninja::JobPath(v.text);
            const bool inBuild = at.starts_with(ninjaBuild + "/");
            // Outside the build directory, below an entry shown whole already.
            if (!inBuild && std::any_of(wholeShown.begin(), wholeShown.end(), [&](const std::string& d) { return at == d || at.starts_with(d + "/"); })) {
                continue;
            }
            fixed.push_back(sandbox::Mount{host, false, at});
            if (inBuild) ninjaShown.push_back(at.substr(ninjaBuild.size() + 1));
        }
        // The outputs of the edges it reads, in the build directory.
        for (const auto& in : job.inputs) {
            if (in.producer.empty() || in.producer == srcdir->producer || isDependency(in)) continue;
            if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(in.producer)), in.text, slash(slash(stage, "out"), in.text))) {
                res.error = *e;
                return res;
            }
        }
        fixed.push_back(sandbox::Mount{slash(stage, "deps"), false, native::DepsDir});
        // The files of dependencies' artifacts, staged where it names them
        // (rule 6): a generated one from its producer's artifact, a
        // workspace one shown there.
        for (const auto& in : depInputs) {
            auto where = stagedWhere(req, in);
            if (!where) {
                res.error = std::format("{}: no dependency's artifact stages {}", req.name, in.text);
                return res;
            }
            const std::string to = slash(slash(stage, "deps"), *where);
            if (in.producer.empty()) {
                const std::string from = slash(root, in.text);
                if (isDirectory(from)) {
                    os::MkdirAll(to, 0777);
                } else {
                    os::MkdirAll(parentPath(to), 0777);
                    writeText(to, "");
                }
                fixed.push_back(sandbox::Mount{from, false, slash(native::DepsDir, *where)});
                continue;
            }
            const std::string dhex = ident::Hex(req.producers.at(in.producer));
            bool file = false;
            if (auto a = cache_.Read(dhex); auto* art = std::get_if<cache::Artifact>(&a)) {
                file = std::any_of(art->files.begin(), art->files.end(), [&](const cache::FileEntry& f) { return f.path == in.text && !f.IsDirectory(); });
            }
            const std::string path = file || in.text.empty() || in.text.ends_with("/") ? in.text : in.text + "/";  // "" is the whole artifact (DSL-037)
            if (auto e = cache_.ExtractFile(dhex, path, to)) {
                res.error = *e;
                return res;
            }
        }
    } else if (native) {
        // The source directory at its fixed path: all of srcdir for the
        // configure and install jobs and a job with a depfile, whose
        // candidate headers it holds; for any other cmake.edge job, only the
        // files it reads.
        namespace native = cmake::native;
        if (!srcdir) {
            res.error = std::format("{}: the job has no srcdir", req.name);
            return res;
        }
        // A test job's: all of srcdir without test_data (CMAKE-003 rule 7).
        auto noData = [&] {
            auto it = job.fields.find("data");
            return it == job.fields.end() || it->second.items.empty();
        };
        auto wholeField = [&] {
            auto it = job.fields.find("whole_srcdir");
            return it == job.fields.end() || it->second.b;
        };
        const bool whole = testJob ? wholeField() : testAll ? noData() : (!edge || depfileEdge);
        std::string srcOnHost;  // where the job's srcdir is on this machine, when it is whole
        if (srcdir->producer.empty()) {
            std::string base = normal(slash(root, srcdir->text));
            srcOnHost = base;
            if (whole) {
                fixed.push_back(sandbox::Mount{base, false, native::SourceDir});
            } else {
                // A test that reads a file of srcdir it isn't given fails
                // with the sandbox's error naming its fixed path (CMAKE-003
                // rule 7).
                if (testJob) spec.watched_at.emplace_back(native::SourceDir, base);
                for (const auto& in : job.inputs) {
                    if (!in.producer.empty()) continue;
                    std::string rel = relativeTo(in.text, srcdir->text);
                    fixed.push_back(sandbox::Mount{slash(root, in.text), false, slash(native::SourceDir, rel)});
                }
            }
        } else {
            const std::string hex = ident::Hex(req.producers.at(srcdir->producer));
            if (!artifactHas(cache_, hex, srcdir->text)) {
                res.error = missingPath(req, srcdir->producer, srcdir->text);
                return res;
            }
            std::string dir = slash(stage, "src");
            // Where the local cache holds a path of the artifact.
            auto inCache = [&](std::string sub) {
                while (sub.ends_with("/")) sub.pop_back();
                return sub.empty() ? cache_.FilesDir(hex) : slash(cache_.FilesDir(hex), sub);
            };
            if (ViewsDependencies()) {
                // The tree, or the files of it the job reads, as the local
                // cache holds them, shown read-only without a copy per job
                // (SANDBOX-001, ADR-0020): a copy for each compile of a large
                // project takes more time and disk than the compile, and
                // every job of a build may be staging at once. Their files
                // are checked first (CACHE-001).
                if (whole) {
                    if (auto e = cache_.Check(hex, srcdir->text)) {
                        res.error = *e;
                        return res;
                    }
                    dir = inCache(srcdir->text);
                } else {
                    for (const auto& in : job.inputs) {
                        if (in.producer != srcdir->producer || in.text.size() <= srcdir->text.size()) continue;
                        if (auto e = cache_.Check(hex, in.text)) {
                            res.error = *e;
                            return res;
                        }
                        fixed.push_back(sandbox::Mount{inCache(in.text), false, slash(native::SourceDir, relativeTo(in.text, srcdir->text))});
                    }
                }
            } else if (whole) {
                os::MkdirAll(dir, 0777);
                if (auto e = cache_.ExtractFile(hex, srcdir->text, dir)) {
                    res.error = *e;
                    return res;
                }
            } else {
                os::MkdirAll(dir, 0777);
                for (const auto& in : job.inputs) {
                    if (in.producer != srcdir->producer || in.text.size() <= srcdir->text.size()) continue;
                    if (auto e = cache_.ExtractFile(hex, in.text, slash(dir, in.text.substr(srcdir->text.size())))) {
                        res.error = *e;
                        return res;
                    }
                }
            }
            srcOnHost = dir;
            // A project in a dependency's artifact has its CMakeLists.txt or
            // meson.build checked once it is staged (CMAKE-001, MESON-001),
            // or its configure or configure.ac (AUTOTOOLS-001 rule 3).
            if (job.kind == "autotools.configure" && !isRegular(slash(dir, "configure")) && !isRegular(slash(dir, "configure.ac"))) {
                std::string dep = srcdir->producer.substr(0, srcdir->producer.rfind('/'));
                res.error = std::format("{}: the directory \"{}\" of the dependency \"{}\", staged at {}, has neither configure nor configure.ac",
                                        req.name, srcdir->text, dep, dir);
                return res;
            }
            const std::string project = native::ProjectFileOf(job.kind);
            if (job.kind.ends_with(".configure") && job.kind != "autotools.configure" && !isRegular(slash(dir, project))) {
                std::string dep = srcdir->producer.substr(0, srcdir->producer.rfind('/'));
                res.error = std::format("{}: the directory \"{}\" of the dependency \"{}\", staged at {}, has no {}", req.name, srcdir->text, dep,
                                        dir, project);
                return res;
            }
            if (whole || !ViewsDependencies()) fixed.push_back(sandbox::Mount{dir, false, native::SourceDir});
        }
        // The build directory at its fixed path, assembled from the files it
        // reads: the configure job's, whole for the install job and a job
        // with a depfile, and the outputs of the cmake.edge jobs it reads.
        std::string build = slash(slash(stage, "out"), "build");
        os::MkdirAll(build, 0777);
        const bool wholeBuild = job.kind.ends_with(".install") || depfileEdge || job.kind == "autotools.build" || testList || testAll;
        if (configured && wholeBuild) {
            if (auto e = cache_.Extract(ident::Hex(req.producers.at(configured->producer)), slash(stage, "out"))) {
                res.error = *e;
                return res;
            }
        }
        // ctest lists a test's command only if it finds its program: an
        // empty stand-in for each file the build graph outputs (CMAKE-003
        // rule 3), whose jobs the listing doesn't wait for.
        if (job.kind == "cmake.test_list") {
            auto graph = cmake::ninja::Parse("build.ninja", [&](const std::string& rel) -> std::optional<std::string> {
                std::string r = normal(rel);
                if (filepath::IsAbs(r)) {
                    if (!r.starts_with(std::string(native::BuildDir) + "/")) return std::nullopt;
                    r = r.substr(std::string(native::BuildDir).size() + 1);
                }
                return readWhole(slash(build, r));
            });
            if (auto* g = std::get_if<cmake::ninja::Graph>(&graph)) {
                for (const auto& e : g->edges) {
                    if (e.phony()) continue;
                    for (std::string o : e.outputs) {
                        o = normal(o);
                        if (filepath::IsAbs(o)) {
                            if (!o.starts_with(std::string(native::BuildDir) + "/")) continue;
                            o = o.substr(std::string(native::BuildDir).size() + 1);
                        }
                        if (o.starts_with("../") || o == "..") continue;
                        const std::string at = slash(build, o);
                        if (exists(at)) continue;
                        os::MkdirAll(parentPath(at), 0777);
                        writeText(at, "");
                        os::Chmod(at, 0755);
                    }
                }
            }
        }
        // rule.autotools's work directory, at the build directory's fixed
        // path: a copy of srcdir for the configure job, the configured tree
        // for the build job, every file with the same modification time
        // (AUTOTOOLS-001 rules 4 and 7).
        if (autotools::IsPrimitive(job.kind)) {
            if (job.kind == "autotools.configure") {
                std::optional<std::string> copied;
                if (srcdir->producer.empty()) {
                    // Its files, as the job's inputs declare them.
                    std::vector<std::string> rels;
                    for (const auto& in : job.inputs) {
                        if (!in.producer.empty()) continue;
                        std::string rel = relativeTo(in.text, srcdir->text);
                        if (!outside(rel)) rels.push_back(rel);
                    }
                    copied = autotools::CopyFiles(srcOnHost, rels, build);
                } else {
                    copied = autotools::CopyTree(srcOnHost, build);
                }
                if (copied) {
                    res.error = std::format("{}: {}", req.name, *copied);
                    return res;
                }
            }
            if (auto e = autotools::Settle(build)) {
                res.error = std::format("{}: {}", req.name, *e);
                return res;
            }
        }
        // The files of the dependencies' artifacts that an edge reads, where
        // configure saw them: below deps, shown at its fixed path (CMAKE-002,
        // MESON-002).
        std::vector<dsl::Value> deps;
        if (auto it = job.fields.find("dependencies"); edge && it != job.fields.end()) deps = it->second.items;
        if (auto it = job.fields.find("prefix_path"); (testJob || testAll) && it != job.fields.end()) deps = std::vector<dsl::Value>(it->second.items.begin(), it->second.items.end());
        auto stageDependency = [&](const dsl::Value& in) -> std::optional<std::optional<std::string>> {
            for (const auto& d : deps) {
                if (in.producer != d.producer || !in.text.starts_with(d.text)) continue;
                const std::string hex = ident::Hex(req.producers.at(d.producer));
                const std::string* st = req.staged.Find(StagedKey(d.producer, d.text));
                std::string root = st ? slash(slash(stage, "deps"), *st) : slash(slash(slash(stage, "deps"), hex), d.text);
                std::string to = slash(root, in.text.substr(d.text.size()));
                bool file = false;
                if (auto a = cache_.Read(hex); auto* art = std::get_if<cache::Artifact>(&a)) {
                    file = std::any_of(art->files.begin(), art->files.end(), [&](const cache::FileEntry& f) { return f.path == in.text; });
                }
                const std::string path = file || in.text.empty() || in.text.ends_with("/") ? in.text : in.text + "/";  // "" is the whole artifact (DSL-037)
                if (req.compdb) compdbStaged.push_back(CompdbPlacement{CompdbPlacement::Kind::file, normal(to), hex, path});
                return cache_.ExtractFile(hex, path, to);
            }
            return std::nullopt;
        };
        for (const auto& in : job.inputs) {
            if (in.producer.empty() || (srcdir && in.producer == srcdir->producer)) continue;
            if (configured && in.producer == configured->producer && (wholeBuild || in.text == configured->text)) continue;
            if (testList) continue;  // only the configure job's artifact (CMAKE-003 rule 3)
            if (auto staged = stageDependency(in)) {
                if (*staged) {
                    res.error = **staged;
                    return res;
                }
                continue;
            }
            if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(in.producer)), in.text, slash(slash(stage, "out"), in.text))) {
                res.error = *e;
                return res;
            }
        }
        fixed.push_back(sandbox::Mount{build, true, native::BuildDir});
        // The dependencies' artifacts it reads, at their fixed path.
        fixed.push_back(sandbox::Mount{slash(stage, "deps"), false, native::DepsDir});
    }
    // The dependency artifacts, shown to the job read-only from the local
    // cache at the paths where it reads them, without a file per job
    // (SANDBOX-001, ADR-0020): where the job sees each (an empty directory
    // or file in its staging directory, the mount point) and the cache's
    // directory or file shown there. On the host, a staged path is read
    // where the cache has it (onHost).
    std::vector<std::pair<std::string, std::string>> views;
    // The places of the views below deps/ that aren't made yet, with
    // whether each is a directory's: when the job's deps/ holds nothing
    // else, they are made in the sandbox's own root, which is in memory
    // and goes with the sandbox, and not in the staging directory, where a
    // compile with hundreds of dependencies would make and remove as
    // many directories on disk (viewPlaces, below).
    std::vector<std::pair<std::string, bool>> viewPlaces;
    const std::string depsBelow = slash(stage, "deps") + "/";
    auto makeViewPlace = [&](const std::string& at, bool dir) -> gopp::error {
        if (dir) return os::MkdirAll(at, 0777);
        gopp::error err = os::MkdirAll(parentPath(at), 0777);
        writeText(at, "");
        return err;
    };
    auto view = [&](const std::string& at, const std::string& from, std::optional<bool> isDir = std::nullopt) -> std::optional<std::string> {
        bool dir = false;
        if (isDir) {
            dir = *isDir;
        } else if (auto t = typeOf(from); t && t->IsDir()) {
            dir = true;
        }
        if (ViewsDependencies() && !req.compdb && !native && at.starts_with(depsBelow)) {
            viewPlaces.emplace_back(at, dir);
        } else if (gopp::error verr = makeViewPlace(at, dir)) {
            return std::format("{}: can't stage {}: {}", req.name, from, errText(verr));
        }
        views.emplace_back(normal(at), normal(from));
        return std::nullopt;
    };
    auto onHost = [&](const std::string& p) -> std::string {
        const std::string n = normal(p);
        const std::pair<std::string, std::string>* best = nullptr;
        std::optional<std::string> rel;
        for (const auto& v : views) {
            if (best && v.first.size() <= best->first.size()) continue;
            if (auto r = below(n, v.first)) {
                best = &v;
                rel = std::move(r);
            }
        }
        if (!best) return p;
        return *rel == "." ? best->second : slash(best->second, *rel);
    };
    // Whether a path lies at or below a view, which shows it already.
    auto viewed = [&](const std::string& p) {
        const std::string n = normal(p);
        return std::any_of(views.begin(), views.end(), [&](const auto& v) { return below(n, v.first).has_value(); });
    };
    // After a failure, what it gets of a producer that didn't succeed
    // (ENGINE-018 rule 5): the directory of a failed one's kept outputs, or
    // none.
    auto afterFailure = [&](const std::string& producer) -> const std::optional<std::string>* {
        if (!req.after_failure) return nullptr;
        auto it = req.after_failure->find(producer);
        return it == req.after_failure->end() ? nullptr : &it->second;
    };
    std::set<std::string> staged;
    for (const auto& [id, pfp] : req.producers) {
        // A native rule.cmake job's inputs are staged above.
        if (native && std::any_of(job.inputs.begin(), job.inputs.end(), [&](const dsl::Value& in) { return in.producer == id; })) continue;
        std::string hex = ident::Hex(pfp);
        if (!staged.insert(hex).second) continue;
        if (const auto* kept = afterFailure(id)) {
            // Copies of what it gets, an empty directory if nothing.
            const std::string at = slash(slash(stage, "deps"), hex);
            os::MkdirAll(at, 0777);
            if (*kept && isDirectory(**kept)) {
                if (auto e = autotools::CopyTree(**kept, at)) {
                    res.error = std::format("{}: {}", req.name, *e);
                    return res;
                }
            }
            continue;
        }
        if (ViewsDependencies()) {
            // Checked by its files' records (CACHE-001), then shown as it is.
            if (auto e = cache_.Check(hex)) {
                res.error = *e;
                return res;
            }
            if (auto e = view(slash(slash(stage, "deps"), hex), cache_.FilesDir(hex))) {
                res.error = *e;
                return res;
            }
            continue;
        }
        // Links, not copies, where the sandbox can't show the cache's own
        // files: the job only reads deps, and a copy of a large artifact for
        // each of many jobs takes them longer than running does. On
        // Windows, copies (depPlace).
        if (auto e = cache_.Extract(hex, slash(slash(stage, "deps"), hex), depPlace)) {
            res.error = *e;
            return res;
        }
    }
    // Where an artifact's files are staged by name, the directory they are
    // all below (CXX-001): <config>/<task>/<artifact>. It is shown whole
    // when it is one producer's alone, and no other such directory lies
    // below or above it; otherwise its files are linked one by one.
    auto nameDir = [](const std::string& where, const std::string& text) -> std::optional<std::string> {
        std::string w = where, t = text;
        while (w.ends_with("/")) w.pop_back();
        while (t.ends_with("/")) t.pop_back();
        // The whole output, as a laid-out artifact's root (DSL-037).
        if (t.empty() && text.empty() && !w.empty()) return w;
        if (t.empty() || !w.ends_with("/" + t)) return std::nullopt;
        std::string dir = w.substr(0, w.size() - t.size() - 1);
        if (dir.empty()) return std::nullopt;
        return dir;
    };
    // directory -> producer, or "" if shared. Found once for the jobs that
    // share the map of what is staged where, as those of a task instance
    // do: it has an entry for each file of each artifact they get.
    static const std::map<std::string, std::string> noNames;
    std::shared_ptr<const std::map<std::string, std::string>> namesMade;
    if (ViewsDependencies() && !req.staged.empty()) {
        const auto stagedMap = req.staged.Hold();  // as it is: one that is other maps isn't made
        std::shared_ptr<StagedNames> entry;
        {
            std::lock_guard lock(stagedNamesMu_);
            if (stagedNames_.size() >= 4096) stagedNames_.clear();
            auto& e = stagedNames_[stagedMap.get()];
            if (!e) e = std::make_shared<StagedNames>();
            entry = e;
        }
        std::lock_guard one(entry->mu);
        if (!entry->by_name || entry->staged.lock() != stagedMap) {
            std::map<std::string, std::string> names;
            std::vector<std::string_view> workspaceFiles;  // where the workspace files of artifacts are staged
            for (const auto& [key, where] : req.staged.Each()) {
                auto nl = key.find('\n');
                if (nl == std::string::npos) continue;
                if (nl == 0) {
                    workspaceFiles.push_back(where);
                    continue;
                }
                const std::string producer = key.substr(0, nl);
                auto dir = nameDir(where, key.substr(nl + 1));
                if (!dir) continue;
                auto [it, added] = names.emplace(*dir, producer);
                if (!added && it->second != producer) it->second.clear();
            }
            if (!names.empty()) std::sort(workspaceFiles.begin(), workspaceFiles.end());
            for (auto it = names.begin(); it != names.end(); ++it) {
                // A directory inside another is no producer's alone, nor
                // is the other.
                const std::string prefix = it->first + "/";
                for (auto other = names.lower_bound(prefix); other != names.end() && other->first.starts_with(prefix); ++other) {
                    it->second.clear();
                    other->second.clear();
                }
                // A directory that also holds a workspace file, as a headers
                // artifact holds the task's headers beside generated ones, is
                // no producer's alone: a view of the producer's artifact there
                // would hide that file.
                const auto w = std::lower_bound(workspaceFiles.begin(), workspaceFiles.end(), std::string_view(prefix));
                if (w != workspaceFiles.end() && w->starts_with(prefix)) it->second.clear();
            }
            entry->staged = stagedMap;
            entry->by_name = std::make_shared<const std::map<std::string, std::string>>(std::move(names));
        }
        namesMade = entry->by_name;
    }
    const std::map<std::string, std::string>& byName = namesMade ? *namesMade : noNames;
    // A workspace directory that it sees whole, whose files are all staged
    // by name in one directory with nothing else there: shown there, as a
    // dependency's artifact is, in place of a copy of each of its files for
    // each job (SANDBOX-001 rule 16). With jolt compdb its files are placed
    // one by one (IDE-002 rule 6).
    std::unordered_set<std::string_view> wsViewed;  // the workspace files so shown, as stageDep names them
    for (const auto& ws : wholeSets) {
        const auto& whole = ws.plan;
        const auto& wsFiles = ws.files;
        if (!ViewsDependencies() || !whole || whole->dirs.empty() || req.compdb || req.staged.empty()) continue;
        const std::string wsPrefix = root.ends_with('/') ? root : root + "/";
        // Which directories, found once for the jobs that share the plan
        // and the map of what is staged where, as a task's compiles do.
        const auto stagedMap = req.staged.Hold();  // as it is: one that is other maps isn't made
        std::shared_ptr<WholeStagedEntry> entry;
        {
            std::lock_guard lock(wholeStagedMu_);
            if (wholeStaged_.size() >= 4096) wholeStaged_.clear();
            auto& e = wholeStaged_[{whole.get(), stagedMap.get()}];
            if (!e) e = std::make_shared<WholeStagedEntry>();
            entry = e;
        }
        std::shared_ptr<const WholeStaged> shown;
        {
            std::lock_guard one(entry->mu);
            // Made for this plan and this map, not for others that were
            // where they are.
            if (!entry->made || entry->plan.lock() != whole || entry->staged.lock() != stagedMap) {
                auto made = std::make_shared<WholeStaged>();
                std::vector<std::string_view> places;  // where anything is staged, sorted
                for (const auto& [key, where] : req.staged.Each()) places.push_back(where);
                std::sort(places.begin(), places.end());
                // By a path as the recipe's values name it: whole, or from
                // the workspace root (on a worker, Relocate).
                auto stagedAt = [&](const std::string& path, bool relative) -> const std::string* {
                    if (!relative) return req.staged.Find(StagedKey({}, path));
                    return path.starts_with(wsPrefix) ? req.staged.Find(StagedKey({}, path.substr(wsPrefix.size()))) : nullptr;
                };
                for (std::uint32_t k = 0; k < whole->dirs.size(); ++k) {
                    const auto& d = whole->dirs[k];
                    if (d.files.empty()) continue;
                    const bool relative = stagedAt(wsFiles[d.files.front()], false) == nullptr;
                    std::string at;
                    bool ok = true;
                    for (std::uint32_t i : d.files) {
                        const std::string& f = wsFiles[i];
                        const std::string* it = stagedAt(f, relative);
                        if (!it) {
                            ok = false;
                            break;
                        }
                        // "/<its path in the directory>"
                        const std::string_view rel = std::string_view(f).substr(d.path.size());
                        const std::string& where = *it;
                        if (where.size() <= rel.size() || !where.ends_with(rel)) {
                            ok = false;
                            break;
                        }
                        const std::string_view dir = std::string_view(where).substr(0, where.size() - rel.size());
                        if (at.empty()) at = dir;
                        ok = at == dir;
                        if (!ok) break;
                    }
                    if (!ok || at.empty()) continue;
                    // Nothing else is staged in it or around it as a view.
                    const std::string lo = at + "/", hi = at + "0";  // '0' follows '/'
                    const auto first = std::lower_bound(places.begin(), places.end(), std::string_view(lo));
                    const auto last = std::lower_bound(places.begin(), places.end(), std::string_view(hi));
                    if (static_cast<std::size_t>(last - first) != d.files.size()) continue;
                    // At it, only the directory itself, as an artifact's
                    // include path is: what the view is.
                    if (const auto same = std::equal_range(places.begin(), places.end(), std::string_view(at)); same.first != same.second) {
                        const std::string* self = stagedAt(d.path, relative);
                        if (same.second - same.first != 1 || !self || *self != at) continue;
                    }
                    if (std::any_of(byName.begin(), byName.end(),
                                    [&](const auto& n) { return !n.second.empty() && (at == n.first || at.starts_with(n.first + "/")); })) {
                        continue;
                    }
                    made->views.push_back(WholeStaged::View{k, std::move(at), relative});
                }
                entry->plan = whole;
                entry->staged = stagedMap;
                entry->made = std::move(made);
            }
            shown = entry->made;
        }
        std::size_t files = 0;
        for (const auto& v : shown->views) files += whole->dirs[v.dir].files.size();
        wsViewed.reserve(wsViewed.size() + files + shown->views.size());
        for (const auto& v : shown->views) {
            const auto& d = whole->dirs[v.dir];
            if (auto e = view(slash(slash(stage, "deps"), v.at), d.path, true)) {
                res.error = *e;
                return res;
            }
            // The directory itself, where it is an artifact's include
            // path, and its files.
            wsViewed.insert(v.relative ? std::string_view(d.path).substr(std::min(wsPrefix.size(), d.path.size())) : std::string_view(d.path));
            for (std::uint32_t i : d.files) wsViewed.insert(v.relative ? std::string_view(wsFiles[i]).substr(wsPrefix.size()) : std::string_view(wsFiles[i]));
        }
    }
    // Its dependencies' artifacts, by name: deps/<config>/<task>/<artifact>/
    // (CXX-001).
    auto stageDep = [&](const std::string& producer, const std::string& text) -> std::optional<std::string> {
        if (producer.empty() && !wsViewed.empty()) {
            std::string_view named = text;
            while (named.size() > 1 && named.ends_with('/')) named.remove_suffix(1);
            if (wsViewed.contains(named)) return std::nullopt;
        }
        const std::string* it = req.staged.Find(StagedKey(producer, text));
        if (!it) return std::nullopt;
        std::string to = slash(slash(stage, "deps"), *it);
        if (exists(to)) return std::nullopt;
        if (const auto* kept = afterFailure(producer)) {
            // A path it doesn't get is absent (ENGINE-018 rule 5).
            if (!*kept) return std::nullopt;
            std::string from = slash(**kept, text);
            while (from.ends_with("/")) from.pop_back();
            if (isDirectory(from)) {
                os::MkdirAll(to, 0777);
                if (auto e = autotools::CopyTree(from, to)) return e;
            } else if (exists(from)) {
                os::MkdirAll(parentPath(to), 0777);
                if (auto err = copyFile(from, to, false)) return std::format("{}: {}", to, errText(err));
            }
            return std::nullopt;
        }
        if (!producer.empty()) {
            const std::string hex = ident::Hex(req.producers.at(producer));
            if (!artifactHas(cache_, hex, text)) return missingPath(req, producer, text);
            if (auto dir = nameDir(*it, text)) {
                auto b = byName.find(*dir);
                if (b != byName.end() && b->second == producer) {
                    if (viewed(slash(slash(stage, "deps"), *dir))) return std::nullopt;
                    return view(slash(slash(stage, "deps"), *dir), cache_.FilesDir(hex));
                }
            }
            if (viewed(to)) return std::nullopt;
            if (auto e = cache_.ExtractFile(hex, text, to, depPlace)) return e;
            if (req.compdb) compdbStaged.push_back(CompdbPlacement{CompdbPlacement::Kind::file, normal(to), hex, text});
            // The files its job added beside it when it finished, such as
            // the file a shared library's soname names, which the linker
            // looks for beside it (AUTOTOOLS-001 rule 9).
            if (!it->ends_with(text)) return std::nullopt;
            const std::string dirOf = it->substr(0, it->size() - text.size());
            for (const auto& a : AddedWith(cache_, hex, text)) {
                const std::string at = slash(slash(stage, "deps"), dirOf + a);
                if (exists(at) || viewed(at)) continue;
                if (auto e = cache_.ExtractFile(hex, a, at, depPlace)) return e;
                if (req.compdb) compdbStaged.push_back(CompdbPlacement{CompdbPlacement::Kind::file, normal(at), hex, a});
            }
            return std::nullopt;
        }
        if (isDirectory(slash(root, text))) {
            os::MkdirAll(to, 0777);
            if (req.compdb) compdbStaged.push_back(CompdbPlacement{CompdbPlacement::Kind::dir, normal(to), {}, {}});
            return std::nullopt;
        }
        os::MkdirAll(parentPath(to), 0777);
        if (auto err = copyFile(slash(root, text), to, false)) return std::format("{}: {}", to, errText(err));
        // A workspace file, which the database names at its real path
        // (IDE-002 rule 6): a link to it where it is placed.
        if (req.compdb) compdbStaged.push_back(CompdbPlacement{CompdbPlacement::Kind::link, normal(to), {}, slash(root, text)});
        return std::nullopt;
    };
    // Its inputs where the list holds them: a compile's candidate headers
    // are a list shared by its task's compiles, in runs of the lists it
    // was merged of, which reading it as one vector would make for good.
    {
        auto stageInputs = [&](std::span<const dsl::Value> run) {
            for (const auto& in : run) {
                if (res.error) return;
                if (auto e = stageDep(in.producer, in.text)) res.error = *e;
            }
        };
        job.inputs.EachRun(stageInputs);
        if (res.error) return res;
    }
    for (const auto& c : job.candidates) {
        if (auto e = stageDep(c.producer, c.text)) {
            res.error = *e;
            return res;
        }
    }
    for (const auto& a : runArgs) {
        for (const auto& seg : a.segments) {
            if (seg.kind != dsl::Segment::Kind::path) continue;
            if (auto e = stageDep(seg.producer, seg.text)) {
                res.error = *e;
                return res;
            }
        }
    }
    for (const auto& [name, lines] : job.files) {
        for (const auto& l : lines) {
            for (const auto& seg : l.segments) {
                if (seg.kind != dsl::Segment::Kind::path) continue;
                if (auto e = stageDep(seg.producer, seg.text)) {
                    res.error = *e;
                    return res;
                }
            }
        }
    }
    mounts.insert(slash(stage, "deps"));
    // A project in a dependency's artifact has its CMakeLists.txt or
    // meson.build checked once it is staged (CMAKE-001, MESON-001).
    const bool opaque = job.kind == "cmake" || job.kind == "meson";
    if (auto it = job.fields.find("srcdir"); opaque && it != job.fields.end() && !it->second.producer.empty()) {
        const dsl::Value& src = it->second;
        if (!artifactHas(cache_, ident::Hex(req.producers.at(src.producer)), src.text)) {
            res.error = missingPath(req, src.producer, src.text);
            return res;
        }
        const std::string project = cmake::native::ProjectFileOf(job.kind);
        const std::string* st = req.staged.Find(StagedKey(src.producer, src.text));
        std::string dir = st ? slash(slash(stage, "deps"), *st)
                                                 : slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(src.producer))), src.text);
        if (!isRegular(onHost(slash(dir, project)))) {
            // The producer's task instance: its job ids are <instance>/<rule>#<n>.
            std::string dep = src.producer.substr(0, src.producer.rfind('/'));
            res.error = std::format("{}: the directory \"{}\" of the dependency \"{}\", staged at {}, has no {}", req.name, src.text, dep,
                                    dir, project);
            return res;
        }
    }
    std::vector<std::string> exes;
    // A task's toolchain runs from its staged outputs (DSL-016).
    std::optional<std::string> sysroot;
    std::string msvcLink;  // an msvc toolchain's link
    cxx::MsvcFlavor msvcFlavor;
    if (req.task_toolchain) {
        const TaskToolchain& tt = *req.task_toolchain;
        auto staged = [&](const dsl::Value& v) { return slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text); };
        t.spec.cc = staged(tt.cc);
        t.spec.cxx = staged(tt.cxx);
        t.spec.ar = staged(tt.ar);
        if (tt.sysroot) sysroot = staged(*tt.sysroot);
        if (tt.link) msvcLink = staged(*tt.link);
        if (tt.rc) t.spec.rc = staged(*tt.rc);  // CXX-017
        // The programs that split debug information, if the export names
        // them (CXX-015, DSL-016 rule 12).
        if (tt.objcopy) t.spec.objcopy = staged(*tt.objcopy);
        if (tt.dsymutil) t.spec.dsymutil = staged(*tt.dsymutil);
        if (tt.strip) t.spec.strip = staged(*tt.strip);
    } else if (t.spec.kind == "msvc") {
        msvcLink = t.spec.link;  // an installed msvc's (CXX-009)
    } else if (auto it = req.config->attrs.find("sysroot"); it != req.config->attrs.end() && it->second.IsPlainString()) {
        // The configuration's sysroot, part of the job's toolchain (DSL-005, SANDBOX-001).
        sysroot = it->second.Plain();
        if (!image && isDirectory(*sysroot)) mounts.insert(*sysroot);  // inside the image, it is the image's (SANDBOX-008)
    }
    if (req.task_toolchain) {
        std::set<std::string, PathLess> dirs;
        std::vector<std::string> programs{t.spec.cc, t.spec.cxx, t.spec.ar};
        if (!msvcLink.empty()) programs.push_back(msvcLink);
        if (!t.spec.rc.empty()) programs.push_back(t.spec.rc);
        for (const auto& p : programs) {
            exes.push_back(p);
            dirs.insert(parentPath(p));
        }
        t.bin_dirs.assign(dirs.begin(), dirs.end());
        // What an msvc toolchain's programs are, which some of its options
        // depend on (CXX-001 rule 3, CXX-004 rule 13).
        if (req.task_toolchain->kind == "msvc") msvcFlavor = MsvcFlavorOf(onHost(t.spec.cc), onHost(t.spec.ar), onHost(msvcLink));
    }
    // Whether an msvc toolchain's resource compiler is LLVM's llvm-rc, whose
    // /? names LLVM, rather than rc.exe (CXX-017 rule 3).
    const bool llvmRc = job.kind == "cxx.resource" && t.spec.kind == "msvc" && !t.spec.rc.empty() &&
                        reportsAs("rc", req.task_toolchain ? onHost(t.spec.rc) : t.spec.rc, "/?", "LLVM");
    // The outputs of the tasks that export environment variables, where
    // their ${root} is (DSL-016).
    for (const auto& x : req.exported_env) {
        // One producer's outputs are its artifact: shown whole where its
        // ${root} is (ADR-0020).
        std::set<std::string> producers;
        for (const auto& f : x.root_files) producers.insert(f.producer);
        if (ViewsDependencies() && producers.size() == 1 && !viewed(slash(slash(stage, "deps"), x.root))) {
            if (auto e = view(slash(slash(stage, "deps"), x.root), cache_.FilesDir(ident::Hex(req.producers.at(*producers.begin()))))) {
                res.error = *e;
                return res;
            }
            continue;
        }
        for (const auto& f : x.root_files) {
            std::string to = slash(slash(slash(stage, "deps"), x.root), f.text);
            if (viewed(to) || exists(to)) continue;
            if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(f.producer)), f.text, to, depPlace)) {
                res.error = *e;
                return res;
            }
        }
        os::MkdirAll(slash(slash(stage, "deps"), x.root), 0777);
    }
    // Each tool's bin artifact, together in one directory, so that the
    // files beside its executable, such as shared libraries, are found
    // (DSL-008).
    std::map<std::string, std::string> toolExes;
    for (const auto& [name, tf] : req.tools) {
        // A program whose task's lib artifact the job gets too (DSL-037
        // rules 10 to 12): its bin and lib artifacts staged by name, at
        // deps/<config>/<task>/bin/ and lib/, side by side, so that its
        // launcher finds ../lib/<name>/ and its rpath $ORIGIN/../lib the
        // shared libraries.
        if (auto at = stagedByName(req, tf)) {
            for (const auto& f : tf.files) {
                if (auto e = stageDep(f.producer, f.text)) {
                    res.error = std::format("{}: can't stage the tool {}: {}", req.name, name, *e);
                    return res;
                }
            }
            if (tf.program) toolExes[name] = slash(slash(stage, "deps"), req.staged.at(StagedKey(tf.program->producer, tf.program->text)));
            for (const auto& [prog, v] : tf.programs) toolExes[name + "." + prog] = slash(slash(stage, "deps"), req.staged.at(StagedKey(v.producer, v.text)));
            continue;
        }
        std::string dir = slash(slash(stage, "tools"), name);
        std::map<std::string, std::string> from;  // path in dir -> where it comes from
        // Its files, and what a link among them names in the same job's
        // artifact, with the links it leads through (CACHE-004 rule 9).
        std::vector<dsl::Value> files(tf.files.begin(), tf.files.end());
        for (std::size_t k = 0; k < files.size(); ++k) {
            const dsl::Value f = files[k];
            std::string src = f.producer.empty() ? slash(root, f.text)
                                                 : onHost(slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(f.producer))), f.text));
            auto [it, added] = from.emplace(f.text, src);
            if (!added) {
                if (it->second == src) continue;
                res.error = std::format("{}: the bin artifact of the tool {} has two files at \"{}\"", req.name, name, f.text);
                return res;
            }
            const std::string to = slash(dir, f.text);
            gopp::error serr = os::MkdirAll(parentPath(to), 0777);
            std::string why;
            // A staged dependency's file is linked, as deps are; the job
            // only reads its tools too. A symbolic link stays a link with
            // its target (CACHE-004), an empty directory an empty directory
            // (CACHE-005).
            const auto type = typeOf(src);
            if (!f.producer.empty() && type && type->IsDir()) {
                serr = os::MkdirAll(to, 0777);
                // A directory of its artifact, with the files below it, as
                // a .NET program's lib/ (DOTNET-003 rule 7).
                std::string prefix = f.text;
                if (!prefix.ends_with('/')) prefix += '/';
                if (auto a = cache_.Read(ident::Hex(req.producers.at(f.producer))); auto* art = std::get_if<cache::Artifact>(&a)) {
                    for (const auto& e : art->files) {
                        if (!e.path.starts_with(prefix) || e.path.size() == prefix.size()) continue;
                        dsl::Value v = dsl::Value::Generated(f.producer, e.path);
                        if (std::find(files.begin(), files.end(), v) == files.end()) files.push_back(std::move(v));
                    }
                }
            } else if (!f.producer.empty() && type && (*type & os::ModeSymlink)) {
                auto [target, lerr] = filepath::Readlink(src);
                serr = lerr;
                if (!lerr) {
                    if (auto lec = cache::PlaceLink(target.str(), to)) why = lec.message();
                }
                // The tool's files are at their paths in the artifact, so
                // what the link names is at its own path too.
                if (auto a = cache_.Read(ident::Hex(req.producers.at(f.producer))); auto* art = std::get_if<cache::Artifact>(&a)) {
                    for (const auto& need : cache::LinkNeeds(art->files, f.text)) files.push_back(dsl::Value::Generated(f.producer, need.path));
                }
            } else if (!f.producer.empty() && ViewsDependencies()) {
                // The cache's file itself, read-only (ADR-0020).
                if (auto e = view(to, src)) {
                    res.error = *e;
                    return res;
                }
                serr = nullptr;
            } else {
                if (!f.producer.empty() && depPlace == cache::LocalCache::Place::link) serr = os::Link(src, to);
                if (f.producer.empty() || serr) serr = copyFile(src, to, true);
            }
            // The files its job added beside it when it finished, such as
            // the file a shared library's soname names (AUTOTOOLS-001 rule 9).
            if (!f.producer.empty()) {
                for (const auto& a : AddedWith(cache_, ident::Hex(req.producers.at(f.producer)), f.text)) {
                    dsl::Value v = dsl::Value::Generated(f.producer, a);
                    if (std::find(files.begin(), files.end(), v) == files.end()) files.push_back(std::move(v));
                }
            }
            if (serr) why = errText(serr);
            if (!why.empty()) {
                res.error = std::format("{}: can't stage the tool {}: {}: {}", req.name, name, src, why);
                return res;
            }
        }
        mounts.insert(dir);
        if (tf.program) toolExes[name] = slash(dir, tf.program->text);
        for (const auto& [prog, v] : tf.programs) toolExes[name + "." + prog] = slash(dir, v.text);
    }
    for (const auto& [name, exe] : toolExes) exes.push_back(exe);
    // The executables its commands may start with that a toolchain from a
    // task built, where they are staged, with the jobs that produced them
    // (DSL-034).
    std::map<std::string, std::string> startable;
    for (const auto& [name, tf] : req.tools) {
        if (tf.program && req.run_toolchains.contains(tf.program->producer)) startable[toolExes.at(name)] = tf.program->producer;
        for (const auto& [prog, v] : tf.programs) {
            if (req.run_toolchains.contains(v.producer)) startable[toolExes.at(name + "." + prog)] = v.producer;
        }
    }
    // Inside an image, its host programs, system programs and toolchain are
    // the image's, which it sees whole, and nothing of the machine's is
    // mounted for them (SANDBOX-008).
    for (const auto& [name, h] : hosts) {
        if (image) break;
        mounts.insert(h.exe);
        exes.push_back(h.exe);
        for (const auto& d : h.dirs) mounts.insert(d);
        for (const auto& [p, id] : h.interpreters) {
            mounts.insert(p);
            exes.push_back(p);
        }
    }
    for (const auto& p : t.spec.programs) {
        mounts.insert(p);
        exes.push_back(p);
    }
    // A python job's interpreter, its standard library and the libpython
    // it loads, or a Nix interpreter's store paths (PYTHON-001 rule 2).
    if (pt && !pt->exe.empty()) {
        mounts.insert(pt->exe);
        exes.push_back(pt->exe);
        for (const auto& d : pt->dirs) mounts.insert(d);
        for (const auto& p : pt->store_paths) mounts.insert(p);
    }
    // The interpreter a python job runs: its toolchain's environment's
    // (PYTHON-001 rule 9), a task's interpreter (rule 10), or the machine's.
    std::string pythonExe;
    if (pt) {
        pythonExe = pt->exe;
        auto staged = [&](const dsl::Value& v) {
            if (const std::string* st = req.staged.Find(StagedKey(v.producer, v.text))) return slash(slash(stage, "deps"), *st);
            return slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
        };
        if (auto it = job.fields.find(python::EnvField); it != job.fields.end() && !it->second.producer.empty()) pythonExe = staged(it->second);
        else if (auto t = job.fields.find(python::TaskInterpreterField); t != job.fields.end() && !t->second.producer.empty()) pythonExe = staged(t->second);
    }
    // The shared libraries of the interpreter it runs, a copy in the
    // environment or a task's, are its program's too.
    if (pt && pythonExe != pt->exe) exes.push_back(pythonExe);
    // A job that uses perl: its interpreter, its core library directories
    // and the libperl it loads, or a Nix interpreter's store paths
    // (PERL-001 rules 2 and 3); never its vendor and site directories.
    // Inside an image, the image's, which it sees whole.
    std::string perlExe, perlLib, perlArtifact;
    if (plt) {
        auto staged = [&](const dsl::Value& v) {
            if (const std::string* st = req.staged.Find(StagedKey(v.producer, v.text))) return slash(slash(stage, "deps"), *st);
            return slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
        };
        perlExe = plt->exe;
        if (!image && !perlTask && !plt->exe.empty()) {
            mounts.insert(plt->exe);
            exes.push_back(plt->exe);
            for (const auto& d : plt->dirs) mounts.insert(d);
            for (const auto& p : plt->store_paths) mounts.insert(p);
        }
        // A task's interpreter (rule 12), and the library directory of a
        // toolchain with modules at its fixed path (rule 8).
        if (auto it = job.fields.find(perl::TaskInterpreterField); it != job.fields.end() && !it->second.producer.empty()) {
            perlExe = staged(it->second);
            exes.push_back(perlExe);
            // Where the toolchain artifact is: the interpreter's path
            // without its path in the artifact (rule 12).
            const std::string rel = "/" + it->second.text;
            perlArtifact = perlExe.ends_with(rel) && perlExe.size() > rel.size() ? perlExe.substr(0, perlExe.size() - rel.size()) : parentPath(perlExe);
        }
        if (auto it = job.fields.find(perl::LibField); it != job.fields.end() && !it->second.producer.empty()) perlLib = staged(it->second);
    }
    // The host configuration's C/C++ toolchain, which links the build
    // scripts of a rust job that cross-compiles (RUST-001 rule 8).
    if (hostLinker) {
        for (const auto& p : hostLinker->spec.programs) {
            mounts.insert(p);
            exes.push_back(p);
        }
        for (const auto& p : hostLinker->spec.runtime_files) mounts.insert(p);
        if (hostLinker->nix) {
            for (const auto& p : hostLinker->nix->store_paths) mounts.insert(p);
        }
    }
    // A go job's toolchain is its GOROOT, or a Nix go's store paths
    // (SANDBOX-001 rule 3); Jolt's Go helper runs go in the job (GO-001).
    // Inside an image, the image's, which the job sees whole (SANDBOX-008).
    if (gt) {
        for (const auto& d : gt->dirs) mounts.insert(d);
        for (const auto& p : gt->store_paths) mounts.insert(p);
        if (!image) {
            mounts.insert(gt->exe);
            exes.push_back(gt->exe);
        }
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which runs go in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, golang::HelperPath});
        exes.push_back(self.str());
    }
    // A rust job's toolchain is its sysroot and cargo, or a Nix toolchain's
    // store paths (SANDBOX-001 rule 3); Jolt's Rust helper runs cargo in
    // the job (RUST-001). The toolchain must have the target's standard
    // library (RUST-001 rule 1).
    if (rt) {
        const bool hasTarget = image ? isDirectory(inside(image->fs, slash(slash(slash(slash(rt->sysroot, "lib"), "rustlib"), rustTarget), "lib")))
                                     : ident::HasRustTarget(*rt, rustTarget);
        if (!hasTarget) {
            res.error = std::format("{}: the rust toolchain \"{}\" ({}, version {}) has no standard library for the target {}", req.name,
                                    req.config->RustToolchain() ? req.config->RustToolchain()->name : std::string("rust"), rt->rustc, rt->version,
                                    rustTarget);
            return res;
        }
        for (const auto& d : rt->dirs) mounts.insert(d);
        for (const auto& p : rt->store_paths) mounts.insert(p);
        for (const auto& exe : {rt->rustc, rt->cargo}) {
            if (image) break;
            mounts.insert(exe);
            exes.push_back(exe);
        }
        // The rustdoc beside rustc, cargo's RUSTDOC (RUST-001 rules 1 and 3),
        // under its path and the file it leads to.
        if (!image && !rt->rustdoc.empty()) {
            mounts.insert(rt->rustdoc);
            mounts.insert(canonical(rt->rustdoc));
            exes.push_back(rt->rustdoc);
        }
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which runs cargo in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, rust::HelperPath});
        exes.push_back(self.str());
        // Its llvm-tools, for coverage (COVERAGE-001 rule 6): in the
        // sysroot, where they and the files their links lead to are
        // mounted with it.
        for (const auto& tool : {rustProfdata, rustLlvmCov}) {
            if (image || tool.empty()) continue;
            exes.push_back(tool);
            if (std::string c = canonical(tool); !c.empty() && c != tool) {
                mounts.insert(c);
                exes.push_back(c);
            }
        }
    }
    // A zig job's toolchain is its executable and library directory, or a
    // Nix zig's store paths (SANDBOX-001 rule 3, ZIG-001 rule 1); Jolt's
    // Zig helper runs zig in the job. Inside an image, the image's, which
    // the job sees whole (ZIG-001 rule 12, SANDBOX-008).
    if (zt) {
        for (const auto& d : zt->dirs) mounts.insert(d);
        for (const auto& p : zt->store_paths) mounts.insert(p);
        if (!image) {
            mounts.insert(zt->exe);
            exes.push_back(zt->exe);
        }
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which runs zig in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, zig::HelperPath});
        exes.push_back(self.str());
    }
    // A dotnet job's toolchain is its dotnet root, or a Nix SDK's store
    // paths, which the job may read (DOTNET-001 rule 3); Jolt's .NET
    // helper runs csc in a dotnet.compile job and lays out a dotnet.bin
    // job's program (DOTNET-003). The packages of the toolchain's
    // dotnet.packages job are where the job reads its artifact.
    std::string dotnetPackages;
    if (dt && dotnetTaskRoot) {
        // The SDK a task provides (DOTNET-001 rule 4): its dotnet root, where
        // it is staged, must hold the dotnet program and one SDK, whose
        // version is the toolchain's, and the targeting pack and the shared
        // runtime of its target framework (rule 2).
        const dsl::Value& v = *dotnetTaskRoot;
        const std::string* st = req.staged.Find(StagedKey(v.producer, v.text));
        const std::string root = st ? slash(slash(stage, "deps"), *st)
                                                        : slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
        auto fieldText = [&](const char* name) {
            auto it = job.fields.find(name);
            return it == job.fields.end() ? std::string() : it->second.Plain();
        };
        auto missing = [&](const std::string& what) {
            res.error = std::format("{}: the task \"{}\" provides the .NET SDK of the dotnet toolchain \"{}\", but its root {} {}", req.name,
                                    fieldText(dotnet::TaskField), fieldText(dotnet::ToolchainField), v.text, what);
            return res;
        };
        std::string exe;
        for (const char* name : {"dotnet", "dotnet.exe"}) {
            if (exe.empty() && isExecutableFile(onHost(slash(root, name)))) exe = slash(root, name);
        }
        if (exe.empty()) return missing("has no dotnet program");
        std::vector<std::string> sdks;
        {
            auto [list, lerr] = os::ReadDir(onHost(slash(root, "sdk")));
            for (const auto& e : list) {
                const std::string n = e->Name().str();
                if (!n.empty() && std::isdigit(static_cast<unsigned char>(n[0])) && isDirectory(onHost(slash(slash(root, "sdk"), n)))) sdks.push_back(n);
            }
        }
        std::sort(sdks.begin(), sdks.end());
        if (sdks.empty()) return missing("holds no SDK in sdk/");
        if (sdks.size() > 1) {
            std::string names;
            for (const auto& s : sdks) names += (names.empty() ? "" : ", ") + s;
            return missing(std::format("holds {} SDKs ({}), not one", sdks.size(), names));
        }
        dt->exe = exe;
        dt->root = root;
        dt->version = sdks.front();
        if (dt->target_framework.empty()) dt->target_framework = ident::DefaultTargetFramework(dt->version);
        if (dt->target_framework.empty()) return missing(std::format("holds the SDK {}, whose version names no target framework", dt->version));
        if (auto m = ident::MissingFramework(onHost(root), dt->target_framework)) {
            const auto at = m->find(" has no ");
            return missing(at == std::string::npos ? *m : m->substr(at + 1));
        }
        // The program, and the shared libraries that the host's and the
        // runtime's libraries it loads need, as its loader resolves them;
        // those in the local cache are read as part of the artifact
        // (SANDBOX-001 rule 19).
        exes.push_back(exe);
        if (!image) {
            for (const char* dir : {"host", "shared"}) {
                std::vector<std::string> files;
                // Staged as links to the cache's files, where it isn't shown
                // as it is.
                (void)treeEntries(onHost(slash(root, dir)), onHost(root), true, files);
                for (const auto& f : files) {
                    if (!f.ends_with(".so")) continue;
                    for (const auto& lib : ident::SharedLibraries(onHost(slash(root, f)), onHost(exe))) {
                        if (!outside(relativeTo(normal(lib), normal(cache_.Dir())))) continue;
                        mounts.insert(lib);
                        if (std::string c = canonical(lib); !c.empty()) mounts.insert(c);
                    }
                }
            }
        }
    }
    if (dt) {
        for (const auto& d : dt->dirs) mounts.insert(d);
        for (const auto& p : dt->store_paths) mounts.insert(p);
        if (!dt->exe.empty() && !dotnetTask) {
            mounts.insert(dt->exe);
            exes.push_back(dt->exe);
        }
        if (dotnet::IsPrimitive(job.kind)) {
            auto [self, serr] = os::Readlink("/proc/self/exe");
            if (serr) {
                res.error = std::format("{}: can't find the jolt executable, which runs csc in the job: {}", req.name, errText(serr));
                return res;
            }
            fixed.push_back(sandbox::Mount{self.str(), false, dotnet::HelperPath});
            exes.push_back(self.str());
        }
        if (auto it = job.fields.find(dotnet::PackagesField); it != job.fields.end() && !it->second.producer.empty()) {
            const dsl::Value& v = it->second;
            if (const std::string* st = req.staged.Find(StagedKey(v.producer, v.text))) dotnetPackages = slash(slash(stage, "deps"), *st);
            else dotnetPackages = slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
        }
    }
    // A Java job's JDK is its home, or a Nix JDK's store paths, or the
    // home a task provides (SANDBOX-001 rule 3, JAVA-001 rules 2 and 3);
    // Jolt's Java helper runs javac, java and the jar packing in the job
    // (JAVA-003). The jars of the java.artifacts job are read where they
    // are staged.
    std::string javaHome, javaJars;
    if (javaJob || toolJava) {
        auto staged = [&](const dsl::Value& v) {
            if (const std::string* st = req.staged.Find(StagedKey(v.producer, v.text))) return slash(slash(stage, "deps"), *st);
            return slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
        };
        if (jdk && jdkTask) {
            javaHome = staged(job.fields.at(java::TaskHomeField));
            // Its bin directory must hold javac, java and jar (rule 3).
            for (const char* prog : {"javac", "java", "jar"}) {
                if (!isRegular(slash(slash(javaHome, "bin"), prog))) {
                    const dsl::Toolchain* named = req.config->JavaToolchain();
                    res.error = std::format("{}: the task \"{}\" provides the JDK of the java toolchain \"{}\", but its home {} has no bin/{}", req.name,
                                            named ? named->task : std::string(), named ? named->name : std::string("java"),
                                            job.fields.at(java::TaskHomeField).text, prog);
                    return res;
                }
            }
            for (const char* prog : {"javac", "java", "jar"}) exes.push_back(slash(slash(javaHome, "bin"), prog));
        } else if (jdk) {
            javaHome = jdk->home;
            for (const auto& d : jdk->dirs) mounts.insert(d);
            for (const auto& p : jdk->store_paths) mounts.insert(p);
            mounts.insert(jdk->home);
            for (const char* prog : {"javac", "java", "jar"}) exes.push_back(slash(slash(jdk->home, "bin"), prog));
        }
        if (auto it = job.fields.find(java::ArtifactsField); it != job.fields.end() && !it->second.producer.empty()) javaJars = staged(it->second);
        // A program's launcher is a shell script (JAVA-003 rule 5).
        if (toolJava && !image && isRegular("/bin/sh")) {
            mounts.insert("/bin/sh");
            exes.push_back("/bin/sh");
        }
        if (javaJob) {
            auto [self, serr] = os::Readlink("/proc/self/exe");
            if (serr) {
                res.error = std::format("{}: can't find the jolt executable, which runs the JDK in the job: {}", req.name, errText(serr));
                return res;
            }
            fixed.push_back(sandbox::Mount{self.str(), false, java::HelperPath});
            exes.push_back(self.str());
        }
    }
    // A job that runs node reads node, npm's package directory and node's
    // headers, or those a task provides (SANDBOX-001 rule 3, NODE-001 rules
    // 1 and 2); Jolt's npm helper runs npm in the job (NODE-001 to
    // NODE-003).
    std::string nodeExe, npmDir, nodePrefix;
    if (nodeJob && nt) {
        if (nodeTask) {
            auto staged = [&](const dsl::Value& v) {
                if (const std::string* st = req.staged.Find(StagedKey(v.producer, v.text))) return slash(slash(stage, "deps"), *st);
                return slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
            };
            nodeExe = staged(job.fields.at(node::TaskNodeField));
            npmDir = staged(job.fields.at(node::TaskNpmField));
            const dsl::Toolchain* named = req.config->NodeToolchain();
            auto missing = [&](const std::string& what) {
                return std::format("{}: the task \"{}\" provides the node toolchain \"{}\", but {}", req.name, named ? named->task : std::string(),
                                   named ? named->name : std::string("node"), what);
            };
            if (!isRegular(onHost(nodeExe))) {
                res.error = missing(std::format("its node {} isn't a file", job.fields.at(node::TaskNodeField).text));
                return res;
            }
            if (!isRegular(onHost(slash(slash(npmDir, "bin"), "npm-cli.js")))) {
                res.error = missing(std::format("its npm {} has no bin/npm-cli.js", job.fields.at(node::TaskNpmField).text));
                return res;
            }
            exes.push_back(nodeExe);
        } else {
            nodeExe = nt->node;
            npmDir = nt->npm;
            for (const auto& d : nt->dirs) mounts.insert(d);
            for (const auto& p : nt->store_paths) mounts.insert(p);
            exes.push_back(nt->node);
        }
        nodePrefix = parentPath(parentPath(nodeExe));
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which runs npm in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, node::HelperPath});
        exes.push_back(self.str());
    }
    // A link that splits its program's debug information: Jolt's helper
    // runs the toolchain's objcopy (CXX-015).
    if (job.kind == "cxx.link" && std::any_of(runArgs.begin(), runArgs.end(), [](const dsl::Value& a) {
            return a.segments.size() == 1 && a.segments[0].kind == dsl::Segment::Kind::placeholder && a.segments[0].text == cxx::SplitHelperPlaceholder;
        })) {
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which splits the debug information in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, cxx::SplitHelperPath});
        exes.push_back(self.str());
    }
    // A lint.run job: Jolt's lint helper runs its program (LINT-001).
    if (lintJob) {
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which runs the linter in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, lint::HelperPath});
        exes.push_back(self.str());
    }
    // A test job of a coverage configuration: Jolt's coverage helper runs
    // its program, and the toolchain's coverage tools convert its data
    // (COVERAGE-001 rule 4).
    if (covJob) {
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which collects the coverage data in the job: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, coverage::HelperPath});
        exes.push_back(self.str());
        for (const auto& p : {covTools.gcov, covTools.llvm_profdata, covTools.llvm_cov}) {
            if (p.empty()) continue;
            mounts.insert(p);
            if (std::string c = canonical(p); !c.empty()) {
                mounts.insert(c);
                exes.push_back(c);
            }
            exes.push_back(p);
        }
        // A task toolchain's tools, staged with the task's outputs: their
        // shared libraries (DSL-016).
        for (const auto& a : runArgs) {
            const std::string head = a.segments.empty() ? std::string() : a.segments.front().text;
            if (a.segments.size() != 2 || a.segments[1].kind != dsl::Segment::Kind::path || a.segments[1].producer.empty()) continue;
            if (head != "--gcov=" && head != "--profdata=" && head != "--cov=") continue;
            if (auto it = req.producers.find(a.segments[1].producer); it != req.producers.end()) {
                exes.push_back(slash(slash(slash(stage, "deps"), ident::Hex(it->second)), a.segments[1].text));
            }
        }
    }
    // gcc's instrumented compile removes a stale data file at the path its
    // object names below /jolt/coverage (COVERAGE-001 rule 3), and a
    // googletest.list job's instrumented program writes its data there:
    // an empty directory of the job's own, which isn't kept.
    if (((job.kind == "cxx.compile" && t.spec.kind == "gcc") || job.kind == "googletest.list") && covField) {
        const std::string dir = slash(slash(stage, "tmp"), "coverage-data");
        os::MkdirAll(dir, 0777);
        fixed.push_back(sandbox::Mount{dir, true, coverage::DataDir});
    }
    for (const auto& p : systemPrograms) {
        if (image) break;
        mounts.insert(p);
        exes.push_back(p);
    }
    // A cxx.tidy job's clang-tidy (CXX-010): a toolchain task's, staged
    // with its outputs, or this machine's.
    if (tidyJob && req.task_toolchain && req.task_toolchain->clang_tidy) {
        const dsl::Value& ct = *req.task_toolchain->clang_tidy;
        tidyExe = slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(ct.producer))), ct.text);
        exes.push_back(tidyExe);
    } else if (tidyJob && !image) {
        // With --remote, the client runs only the cxx.tidy jobs whose
        // chosen clang-tidy identity its own has (CXX-010 rule 12).
        if (tidyExe.empty()) {
            res.error = std::format("{}: the toolchain of the configuration \"{}\" has no clang-tidy on {}", req.name, req.config->name, machineName());
            return res;
        }
        for (const auto& p : tidyMounts) mounts.insert(p);
        exes.push_back(tidyExe);
        if (std::string c = canonical(tidyExe); !c.empty()) exes.push_back(c);
    }
    // A CMake or Meson project's source directory as one mount: its files
    // are the job's inputs (CMAKE-001, MESON-001).
    if (auto it = job.fields.find("srcdir"); opaque && it != job.fields.end() && it->second.producer.empty()) {
        mounts.insert(normal(slash(root, it->second.text)));
    }
    // A Nix toolchain's store paths, for every job like any toolchain (CXX-005).
    if (t.nix) {
        for (const auto& p : t.nix->store_paths) mounts.insert(p);
    }
    // Each system library under the name it resolves to and the file that
    // name links to (DSL-018, SANDBOX-001).
    for (const auto& p : syslibPaths) {
        mounts.insert(p);
        mounts.insert(canonical(p));
    }
    // The include and library directories of its system libraries'
    // pkg-config modules (PKGCONFIG-002, SANDBOX-001).
    for (const auto& d : moduleDirs) {
        if (!image && isDirectory(d)) mounts.insert(d);  // inside an image, the image's (SANDBOX-008)
    }
    // Jolt's pkg-config, first on the PATH of a job of rule.cmake or
    // rule.meson that runs the project's commands (PKGCONFIG-001): this
    // executable at a fixed path, which answers as pkg-config under that
    // name, with the directories it searches and the modules of the task's
    // system libraries (PKGCONFIG-002).
    if (pkgconfigJob) {
        const std::string pc = slash(stage, "pkgconfig"), at = pkgconfig::JobDir;
        os::MkdirAll(slash(pc, "syslib"), 0777);
        // A configure or opaque job lists its directories among its files
        // (pkgconfig::PathFile, written below); an imported job searches its
        // dependencies' install trees, where they are staged (CMAKE-002,
        // MESON-002).
        std::string dirs;
        if (auto it = job.fields.find("dependencies"); edge && it != job.fields.end()) {
            for (const auto& d : it->second.items) {
                const std::string* st = req.staged.Find(StagedKey(d.producer, d.text));
                if (!st) continue;
                std::string prefix = slash(cmake::native::DepsDir, *st);
                for (const char* sub : {"lib/pkgconfig", "share/pkgconfig"}) dirs += normal(slash(prefix, sub)) + "\n";
            }
        }
        writeText(slash(pc, "path"), dirs);
        for (const auto& m : modules) writeText(slash(slash(pc, "syslib"), m->resolved.module + ".pc"), pkgconfig::Flattened(m->resolved));
        auto [self, serr] = os::Readlink("/proc/self/exe");
        if (serr) {
            res.error = std::format("{}: can't find the jolt executable, which is the job's pkg-config: {}", req.name, errText(serr));
            return res;
        }
        fixed.push_back(sandbox::Mount{self.str(), false, slash(slash(at, "bin"), "pkg-config")});
        fixed.push_back(sandbox::Mount{slash(pc, "path"), false, slash(at, "path")});
        fixed.push_back(sandbox::Mount{slash(pc, "syslib"), false, slash(at, "syslib")});
        exes.push_back(self.str());
    }
    for (const auto* dirs : {&t.spec.include_dirs, &t.spec.c_include_dirs}) {
        for (const auto& d : *dirs) {
            if (!image && exists(d)) mounts.insert(d);
        }
    }
    // The default library directories the compiler reports for the job's
    // target, -print-search-dirs' libraries (SANDBOX-001 rule 3): clang
    // selects a GCC installation, and with it libstdc++'s include
    // directories, only when it finds that installation's files there.
    // The directory it is, and the path the compiler names it by, a link
    // there being a link in the sandbox too (/lib to usr/lib). A path that
    // goes up with ".." names the directory it resolves to on the machine,
    // /lib/../lib64 being /usr/lib64 where /lib links to usr/lib: the links
    // before its first ".." are links in the sandbox too, so that it
    // resolves there the same way. Their files are no part of the
    // toolchain's identity, except its runtime files (IDENT-001 rule 10).
    // Of a system library directory, /usr/lib/x86_64-linux-gnu or /usr/lib,
    // the job reads only the runtime files, mounted below: a library there
    // it links only as a system library (DSL-018 rule 7). The compiler's
    // own directories below them, /usr/lib/gcc/x86_64-linux-gnu/16, whole.
    for (const auto& d : t.spec.library_dirs) {
        if (image || !isDirectory(d) || !filepath::IsAbs(d)) continue;
        // Resolved element by element, not cleaned first as canonical()'s
        // filepath::Abs would, which would take /lib/.. for /.
        auto [resolved, rerr] = filepath::EvalSymlinks(d);
        if (rerr) continue;
        const std::string real = resolved.str();
        if (systemLibraryDir(real)) continue;
        mounts.insert(real);
        if (("/" + d + "/").find("/../") == std::string::npos) {
            mounts.insert(filepath::Clean(d).str());
            continue;
        }
        std::string prefix;
        for (std::size_t a = 0; a < d.size();) {
            std::size_t b = d.find('/', a);
            if (b == std::string::npos) b = d.size();
            const std::string e = d.substr(a, b - a);
            a = b + 1;
            if (e == "..") break;
            if (e.empty() || e == ".") continue;
            prefix += "/" + e;
            // A link shown in the sandbox shows the directory it links to
            // whole, which a system library directory isn't (/lib to usr/lib).
            if (auto type = typeOf(prefix); type && (*type & os::ModeSymlink) && !holdsSystemLibraryDir(canonical(prefix))) {
                mounts.insert(prefix);
            }
        }
    }
    for (const auto& p : t.spec.runtime_files) mounts.insert(p);
    // The shared libraries of its programs, and the machine's loader cache;
    // inside an image, its own, and programs of tools and dependencies find
    // theirs there too (SANDBOX-008).
    for (const auto& exe : exes) {
        if (image) break;
        for (const auto& lib : sharedLibraries(onHost(exe))) mounts.insert(lib);
    }
    // A resource compiler linked with glibc converts the script's strings
    // to UTF-16 with iconv, which loads glibc's gconv modules beside it
    // (windres of a distribution's MinGW): without them its strings would
    // be empty (CXX-017 rule 3).
    if (job.kind == "cxx.resource" && !image && !t.spec.rc.empty()) {
        for (const auto& lib : sharedLibraries(onHost(t.spec.rc))) {
            if (fileName(lib) != "libc.so.6") continue;
            for (const std::string& l : {lib, canonical(lib)}) {
                if (const std::string dir = slash(parentPath(l), "gconv"); !l.empty() && isDirectory(dir)) mounts.insert(dir);
            }
        }
    }
    // An executable of a dependency artifact that its command runs, as an
    // argument or within one: the loader and the shared libraries it needs,
    // as the machine's loader resolves them, under the name it resolves to
    // and the file that name links to. Those in the local cache, beside it
    // in its artifact, are read as part of the artifact (SANDBOX-001 rule 19).
    for (const auto& a : runArgs) {
        if (image) break;
        for (const auto& seg : a.segments) {
            if (seg.kind != dsl::Segment::Kind::path || seg.producer.empty()) continue;
            auto pit = req.producers.find(seg.producer);
            if (pit == req.producers.end()) continue;
            const std::string* st = req.staged.Find(StagedKey(seg.producer, seg.text));
            const std::string at = st ? slash(slash(stage, "deps"), *st)
                                                          : slash(slash(slash(stage, "deps"), ident::Hex(pit->second)), seg.text);
            // Only an executable: an archive or a data file among the
            // arguments (a link's big.a) isn't run, and isn't read here.
            const std::string host = onHost(at);
            if (!isExecutableFile(host)) continue;
            if (req.run_toolchains.contains(seg.producer)) startable[at] = seg.producer;  // DSL-034
            for (const auto& lib : sharedLibraries(host)) {
                if (!outside(relativeTo(normal(lib), normal(cache_.Dir())))) continue;
                mounts.insert(lib);
                if (std::string c = canonical(lib); !c.empty()) mounts.insert(c);
            }
        }
    }
    // What a view shows already isn't mounted again: a mount point can't
    // be made inside the read-only view.
    for (auto it = mounts.begin(); it != mounts.end();) {
        it = viewed(*it) ? mounts.erase(it) : std::next(it);
    }
    if (!image && exists("/etc/ld.so.cache")) mounts.insert("/etc/ld.so.cache");
    // The workspace files it reads must be those the build indexed, which
    // its fingerprint covers: one that changed since fails the job, and no
    // artifact is stored under that fingerprint (DIST-001).
    for (const auto& p : mounts) {
        if (auto changed = index_.Changed(p)) {
            res.error = std::format("{}: {}", req.name, *changed);
            return res;
        }
    }
    // Those in the directories it sees whole too.
    for (const auto& ws : wholeSets) {
        if (!ws.plan) continue;
        for (const auto& d : ws.plan->dirs) {
            for (std::uint32_t i : d.files) {
                if (auto changed = index_.Changed(ws.files[i])) {
                    res.error = std::format("{}: {}", req.name, *changed);
                    return res;
                }
            }
        }
    }
    for (const auto& m : fixed) {
        if (m.writable) continue;
        if (auto changed = index_.Changed(m.path)) {
            res.error = std::format("{}: {}", req.name, *changed);
            return res;
        }
    }
    for (const auto& m : mounts) spec.mounts.push_back(sandbox::Mount{m, false});
    for (const auto& [at, from] : views) {
        spec.mounts.push_back(sandbox::Mount{from, false, at});
        // The native modes' jobs see deps at its fixed path (CMAKE-002).
        if (native) {
            auto rel = relativeTo(at, slash(stage, "deps"));
            if (!outside(rel)) spec.mounts.push_back(sandbox::Mount{from, false, slash(cmake::native::DepsDir, rel)});
        }
    }
    // The places of the views below deps/ (viewPlaces): in the sandbox's
    // root, which makes them, if the staging directory's deps/ holds
    // nothing: it isn't mounted then, and the job sees at its path a
    // directory of the root with the views in it, read-only as the root
    // is. Otherwise in the staging directory, as before.
    auto makeViewPlaces = [&]() -> std::optional<std::string> {
        for (const auto& [at, dir] : viewPlaces) {
            if (gopp::error verr = makeViewPlace(at, dir)) return std::format("{}: can't stage {}: {}", req.name, at, errText(verr));
        }
        return std::nullopt;
    };
    bool viewPlacesInRoot = false;
    if (!viewPlaces.empty()) {
        const std::string depsDir = slash(stage, "deps");
        if (auto [entries, derr] = os::ReadDir(depsDir); !derr && entries.empty()) {
            viewPlacesInRoot = std::erase_if(spec.mounts, [&](const sandbox::Mount& m) { return m.at.empty() && m.path == depsDir; }) == 1;
        }
        if (!viewPlacesInRoot) {
            if (auto e = makeViewPlaces()) {
                res.error = *e;
                return res;
            }
        }
    }
    spec.mounts.push_back(sandbox::Mount{slash(stage, "out"), true});
    for (const auto& m : fixed) spec.mounts.push_back(m);
    // The system libraries of a gcc or clang toolchain from a task, found in
    // its staged toolchain artifact only: in the library directories its
    // driver reports there, with --sysroot, and pkg-config modules in their
    // pkgconfig directories, whose -I and -L directories are the sysroot's
    // (DSL-040). The job reads them in the artifact, which it sees already.
    if (syslibsInToolchain && ((!req.syslibs.empty() && job.kind == "cxx.link") || !toolchainModules.empty())) {
        const TaskToolchain& tt = *req.task_toolchain;
        auto stagedDir = [&](const dsl::Value& v) { return slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))); };
        std::vector<std::string> artifact;  // where the toolchain artifact is staged
        for (const dsl::Value* v : {&tt.cc, &tt.cxx, &tt.ar, tt.sysroot ? &*tt.sysroot : nullptr}) {
            if (v && std::find(artifact.begin(), artifact.end(), stagedDir(*v)) == artifact.end()) artifact.push_back(stagedDir(*v));
        }
        auto inArtifact = [&](const std::string& d) {
            return std::any_of(artifact.begin(), artifact.end(), [&](const std::string& a) { return !outside(relativeTo(normal(d), a)); });
        };
        // A path on this machine as it is staged: the views of the
        // artifact are read where they are.
        auto staged = [&](const std::string& p) -> std::string {
            const std::string n = normal(p);
            for (const auto& a : artifact) {
                const std::string h = normal(onHost(a));
                if (auto rel = relativeTo(n, h); !outside(rel)) return rel == "." ? a : slash(a, rel);
            }
            return n;
        };
        const std::string sysrootAt = tt.sysroot ? normal(slash(stagedDir(*tt.sysroot), tt.sysroot->text)) : std::string();
        std::string key = "syslibs";
        for (const dsl::Value* v : {&tt.cxx, tt.sysroot ? &*tt.sysroot : nullptr}) {
            if (v) key += "\n" + ident::Hex(req.producers.at(v->producer)) + "\n" + v->text;
        }
        // The driver runs in the job's sandbox as it is so far, seeing its
        // staging directory at its fixed paths, as the job will.
        sandbox::Spec q = spec;
        q.tmp = slash(stage, "tmp");
        q.home = slash(stage, "home");
        for (auto& m : q.mounts) {
            if (!m.at.empty()) m.at = inJob(m.at);
            else if (std::string at = inJob(m.path); at != m.path) m.at = at;
        }
        q.tmp_at = atFixed ? inJob(q.tmp) : std::string();
        q.home_at = atFixed ? inJob(q.home) : std::string();
        auto reported = toolchainLibraryDirs(key, q, t.spec.cxx, sysrootAt, stage, inJob, fromJob);
        if (auto* e = std::get_if<std::string>(&reported)) {
            res.error = std::format("{}: the toolchain of the task \"{}\": {}", req.name, tt.task, *e);
            return res;
        }
        std::vector<std::string> libraryDirs;  // as staged, in order (rule 2)
        for (const auto& d : std::get<std::vector<std::string>>(reported)) {
            const std::string n = normal(d);
            if (inArtifact(n) && isDirectory(onHost(n)) && std::find(libraryDirs.begin(), libraryDirs.end(), n) == libraryDirs.end()) {
                libraryDirs.push_back(n);
            }
        }
        auto findLib = [&](const std::vector<std::string>& dirs, const std::string& lib) -> std::optional<std::string> {
            for (const auto& d : dirs) {
                for (const char* ext : {".so", ".a"}) {
                    if (isRegular(onHost(slash(d, "lib" + lib + ext)))) return slash(d, "lib" + lib + ext);
                }
            }
            return std::nullopt;
        };
        // Each name of its libs (rule 4).
        if (job.kind == "cxx.link") {
            for (const auto& [name, libs] : req.syslibs) {
                for (const auto& lib : libs) {
                    if (findLib(libraryDirs, lib)) continue;
                    res.error = std::format("{}: the system library \"{}\" needs lib{}, which isn't in the toolchain artifact of the task \"{}\"", req.name,
                                            name, lib, tt.task);
                    return res;
                }
            }
        }
        // Its pkg-config modules (rules 5 to 8).
        std::vector<pkgconfig::SearchDir> searched;
        for (const auto& d : pkgconfig::SyslibSearchDirs("", libraryDirs)) {
            if (inArtifact(d)) searched.push_back(pkgconfig::SearchDir{normal(onHost(d)), false});
        }
        pkgconfig::Resolver resolver(searched);
        for (const auto& [name, module] : toolchainModules) {
            auto resolved = pkgconfig::Resolve(resolver, module);
            if (auto* e = std::get_if<std::string>(&resolved)) {
                res.error = *e == pkgconfig::NotFound(module)
                                ? std::format("{}: the system library \"{}\" needs the pkg-config module \"{}\", which isn't in the toolchain artifact of the "
                                              "task \"{}\": {}",
                                              req.name, name, module, tt.task, *e)
                                : std::format("{}: the pkg-config module \"{}\" of the system library \"{}\" in the toolchain artifact of the task \"{}\": {}",
                                              req.name, module, name, tt.task, *e);
                return res;
            }
            auto m = std::make_shared<SyslibModule>();
            m->resolved = std::get<pkgconfig::Resolved>(std::move(resolved));
            // An -I or -L directory: the sysroot's for an absolute one, as
            // PKG_CONFIG_SYSROOT_DIR makes it, unless it lies in the
            // artifact already, where the job sees it; one that lies
            // outside it fails the job (rules 6 to 8).
            auto relocate = [&](std::vector<std::string>* dirs) {
                return [&, dirs](const std::string& dir) -> std::optional<std::string> {
                    if (!filepath::IsAbs(dir)) return dir;
                    std::string d = staged(dir);
                    if (!inArtifact(d)) d = pkgconfig::InSysroot(d, sysrootAt);
                    if (!inArtifact(d)) return std::nullopt;
                    if (dirs && std::find(dirs->begin(), dirs->end(), d) == dirs->end()) dirs->push_back(d);
                    return inJob(d);
                };
            };
            std::optional<std::string> escaped = pkgconfig::RelocateDirs(m->resolved.cflags, relocate(&m->include_dirs));
            if (auto e = pkgconfig::RelocateDirs(m->resolved.libs, relocate(&m->lib_dirs)); !escaped) escaped = e;
            if (auto e = pkgconfig::RelocateDirs(m->resolved.static_libs, relocate(nullptr)); !escaped) escaped = e;
            if (escaped) {
                res.error = std::format("{}: the pkg-config module \"{}\" of the system library \"{}\" names the directory \"{}\", which isn't in the "
                                        "toolchain artifact of the task \"{}\"",
                                        req.name, module, name, *escaped, tt.task);
                return res;
            }
            if (moduleCflags && !pkgconfigJob && !resolvesLibraries) {
                const auto& cf = m->resolved.cflags;
                for (std::size_t k = 0; k < cf.size(); ++k) {
                    const bool own = cf[k].starts_with("-I") || cf[k].starts_with("-D") || cf[k].starts_with("-U");
                    auto& to = own ? moduleFlags : moduleOtherCflags;
                    to.push_back(cf[k]);
                    if (own && cf[k].size() == 2 && k + 1 < cf.size()) to.push_back(cf[++k]);  // -I <dir>
                }
            }
            if (moduleLibs) {
                // Each -l in the module's library directories, or the
                // toolchain's.
                std::vector<std::string> dirs = m->lib_dirs;
                dirs.insert(dirs.end(), libraryDirs.begin(), libraryDirs.end());
                for (const auto& f : m->resolved.libs) {
                    if (!f.starts_with("-l") || f.size() <= 2 || findLib(dirs, f.substr(2))) continue;
                    res.error = std::format("{}: the system library \"{}\" needs lib{} of the pkg-config module \"{}\", which isn't in the toolchain "
                                            "artifact of the task \"{}\"",
                                            req.name, name, f.substr(2), module, tt.task);
                    return res;
                }
                if (!pkgconfigJob && !resolvesLibraries) moduleFlags.insert(moduleFlags.end(), m->resolved.libs.begin(), m->resolved.libs.end());
            }
            modules.push_back(m);
        }
        // A job that runs Jolt's pkg-config answers them (PKGCONFIG-002 rule 6).
        if (pkgconfigJob) {
            const std::string dir = slash(slash(stage, "pkgconfig"), "syslib");
            for (const auto& m : modules) writeText(slash(dir, m->resolved.module + ".pc"), pkgconfig::Flattened(m->resolved));
        }
    }

    // The command, with its placeholders substituted on this machine (DSL-008).
    // PATH's list separator: ':', ';' on Windows (SANDBOX-001 rule 9).
    const std::string sep(1, gopp::filepath::ListSeparator);
    std::string path;
    for (const auto& b : t.bin_dirs) path += (path.empty() ? "" : sep) + b;
    for (const auto& [name, h] : hosts) {
        path += (path.empty() ? "" : sep) + parentPath(h.exe);
        // The interpreter that env finds on PATH (MESON-001).
        if (h.interpreters.size() > 1 && h.interpreter) path += sep + parentPath(*h.interpreter);
    }
    // Programs such as /bin/sh are also found by name: Nix's ninja runs sh
    // through PATH (CMAKE-001).
    for (const auto& p : systemPrograms) path += (path.empty() ? "" : sep) + parentPath(p);
    if (gt) path += (path.empty() ? "" : sep) + slash(gt->goroot, "bin");
    if (rt) {
        path += (path.empty() ? "" : sep) + slash(rt->sysroot, "bin");
        path += sep + parentPath(rt->cargo);
    }
    // node first (NODE-001 rule 7).
    if (!nodeExe.empty()) path = parentPath(nodeExe) + (path.empty() ? "" : sep) + path;
    // Inside an image, the image's PATH (SANDBOX-008).
    if (image) path = image->path;
    // Jolt's pkg-config before every other program (PKGCONFIG-001).
    if (pkgconfigJob) path = slash(pkgconfig::JobDir, "bin") + (path.empty() ? "" : sep) + path;
    // The tag that turns the timestamps off for the doxygen a doxygen job
    // runs, from the version it reports (DOCS-002 rule 3).
    std::string doxygenTimestamp;
    if (doxygenJob && hosts.contains("doxygen")) {
        std::optional<std::string> version;
        if (image) {
            auto v = runInRoot(*image, {hosts.at("doxygen").exe, "--version"}, {});
            if (auto* e = std::get_if<1>(&v)) {
                res.error = std::format("{}: {}", req.name, *e);
                return res;
            }
            version = std::get<0>(v);
        } else {
            version = ident::Output({hosts.at("doxygen").exe, "--version"});
        }
        if (!version) {
            res.error = std::format("{}: {} --version failed", req.name, hosts.at("doxygen").exe);
            return res;
        }
        doxygenTimestamp = docs::TimestampTag(*version);
    }
    bool dropArg = false;  // the argument expanded last is left out (cxx::MsvcOption)
    auto expand = [&](const dsl::Value& a, std::string& arg) -> bool {
        for (const auto& s : a.segments) {
            switch (s.kind) {
            case dsl::Segment::Kind::text: arg += s.text; break;
            case dsl::Segment::Kind::path: {
                // The jobs of the native modes see their dependencies at a
                // fixed path (CMAKE-002, MESON-002).
                const std::string depsAt = native ? std::string(cmake::native::DepsDir) : slash(stage, "deps");
                if (const std::string* it = req.staged.Find(StagedKey(s.producer, s.text))) {
                    arg += slash(depsAt, *it);
                } else {
                    arg += s.producer.empty() ? slash(root, s.text) : slash(slash(depsAt, ident::Hex(req.producers.at(s.producer))), s.text);
                }
                break;
            }
            case dsl::Segment::Kind::placeholder:
                if (s.text == "out") {
                    arg += slash(stage, "out");
                } else if (s.text == cxx::GchStemPlaceholder) {
                    // gcc's precompiled header by the name of its header
                    // (CXX-016 rule 6).
                    if (arg.ends_with(".gch")) arg.resize(arg.size() - 4);
                } else if (s.text == "ws") {
                    arg += root;
                } else if (s.text == "deps") {
                    arg += slash(stage, "deps");
                } else if (s.text == "home") {
                    arg += slash(stage, "home");
                } else if (s.text == "tmp") {
                    arg += slash(stage, "tmp");
                } else if (s.text == "toolchain.cc") {
                    arg += t.spec.cc;
                } else if (s.text == "toolchain.cxx") {
                    arg += t.spec.cxx;
                } else if (s.text == "toolchain.ar") {
                    arg += t.spec.ar;
                } else if (s.text == cxx::MsvcCl) {
                    arg += t.spec.cc;  // an msvc toolchain's cl (CXX-004)
                } else if (s.text == cxx::MsvcLib) {
                    arg += t.spec.ar;
                } else if (s.text == cxx::MsvcLink && !msvcLink.empty()) {
                    arg += msvcLink;
                } else if (s.text == cxx::RcPlaceholder && !t.spec.rc.empty()) {
                    arg += t.spec.rc;  // windres, llvm-rc or rc.exe (CXX-017)
                } else if (s.text == cxx::MsvcIfLlvmRc || s.text == cxx::MsvcIfRcExe) {
                    // An argument of only one kind of msvc resource
                    // compiler (CXX-017 rule 3).
                    if (llvmRc != (s.text == cxx::MsvcIfLlvmRc)) dropArg = true;
                } else if (auto o = cxx::MsvcOption(s.text, msvcFlavor)) {
                    // An option that depends on the msvc toolchain's
                    // programs (CXX-001 rule 3, CXX-004 rule 13).
                    if (o->empty()) dropArg = true;
                    arg += *o;
                } else if (s.text == cxx::TidyPlaceholder && tidyJob) {
                    arg += tidyExe;  // CXX-010
                } else if (s.text == cxx::LtoArchiver && !t.spec.lto_ar.empty()) {
                    arg += t.spec.lto_ar;  // gcc-ar or llvm-ar (CXX-013)
                } else if (s.text == cxx::ObjcopyPlaceholder && !t.spec.objcopy.empty()) {
                    arg += t.spec.objcopy;  // CXX-015
                } else if (s.text == cxx::DsymutilPlaceholder && !t.spec.dsymutil.empty()) {
                    arg += t.spec.dsymutil;
                } else if (s.text == cxx::StripPlaceholder && !t.spec.strip.empty()) {
                    arg += t.spec.strip;
                } else if (s.text == cxx::SplitHelperPlaceholder) {
                    arg += cxx::SplitHelperPath;
                } else if (s.text == "toolchain.scan_deps" && !t.spec.scan_deps.empty()) {
                    arg += t.spec.scan_deps;  // clang's scanner (CXX-006)
                } else if (s.text == autotools::TargetPlaceholder && !t.spec.target.empty()) {
                    arg += t.spec.target;  // AUTOTOOLS-001 rule 6
                } else if (s.text == "toolchain.sysroot" && sysroot) {
                    // From the toolchain task, or the configuration's sysroot (DSL-016, CXX-004).
                    arg += *sysroot;
                } else if (s.text == "cpus") {
                    arg += cpusMarker;  // substituted below, once the CPUs are granted
                } else if (s.text.starts_with("tool:") && toolExes.contains(s.text.substr(5))) {
                    arg += toolExes.at(s.text.substr(5));
                } else if (s.text == meson::InterpreterPlaceholder && hosts.contains("meson") && hosts.at("meson").interpreter) {
                    arg += *hosts.at("meson").interpreter;  // MESON-002
                } else if (s.text == golang::GoPlaceholder && gt) {
                    arg += gt->exe;  // GO-001
                } else if (s.text == golang::HelperPlaceholder && gt) {
                    arg += golang::HelperPath;
                } else if (s.text == python::InterpreterPlaceholder && pt) {
                    arg += pythonExe;  // PYTHON-001
                } else if (s.text == perl::InterpreterPlaceholder && plt) {
                    arg += perlExe;  // PERL-001
                } else if (s.text == rust::CargoPlaceholder && rt) {
                    arg += rt->cargo;  // RUST-001
                } else if (s.text == rust::RustcPlaceholder && rt) {
                    arg += rt->rustc;
                } else if (s.text == rust::HelperPlaceholder && rt) {
                    arg += rust::HelperPath;
                } else if (s.text == rust::LlvmProfdataPlaceholder && rt) {
                    arg += rustProfdata;  // COVERAGE-001
                } else if (s.text == rust::LlvmCovPlaceholder && rt) {
                    arg += rustLlvmCov;
                } else if (s.text == zig::ZigPlaceholder && zt) {
                    arg += zt->exe;  // ZIG-001
                } else if (s.text == zig::HelperPlaceholder && zt) {
                    arg += zig::HelperPath;
                } else if (s.text == dotnet::HelperPlaceholder && dt) {
                    arg += dotnet::HelperPath;  // DOTNET-003
                } else if (s.text == dotnet::DotnetPlaceholder && dt) {
                    arg += dt->exe;
                } else if (s.text == dotnet::RootPlaceholder && dt) {
                    arg += dt->root;
                } else if (s.text == dotnet::SdkPlaceholder && dt) {
                    arg += dt->version;
                } else if (s.text == dotnet::FrameworkPlaceholder && dt) {
                    arg += dt->target_framework;
                } else if (s.text == dotnet::PackagesPlaceholder && dt) {
                    arg += dotnetPackages;
                } else if (s.text == node::HelperPlaceholder && nodeJob) {
                    arg += node::HelperPath;  // NODE-001 to NODE-003
                } else if (s.text == node::NodePlaceholder && !nodeExe.empty()) {
                    arg += nodeExe;
                } else if (s.text == node::NpmPlaceholder && !npmDir.empty()) {
                    arg += npmDir;
                } else if (s.text == node::PrefixPlaceholder && !nodePrefix.empty()) {
                    arg += nodePrefix;
                } else if (s.text == java::HelperPlaceholder && javaJob) {
                    arg += java::HelperPath;  // JAVA-003
                } else if (s.text == java::HomePlaceholder && !javaHome.empty()) {
                    arg += javaHome;
                } else if (s.text == java::RepositoryPlaceholder && !javaJars.empty()) {
                    arg += javaJars;
                } else if (s.text == lint::HelperPlaceholder && lintJob) {
                    arg += lint::HelperPath;  // LINT-001
                } else if (s.text == coverage::HelperPlaceholder && covJob) {
                    arg += coverage::HelperPath;  // COVERAGE-001
                } else if (s.text == "coverage.mode" && covJob) {
                    arg += t.spec.kind;
                } else if (s.text == coverage::GcovPlaceholder && covJob) {
                    arg += covTools.gcov;
                } else if (s.text == coverage::ProfdataPlaceholder && covJob) {
                    arg += covTools.llvm_profdata;
                } else if (s.text == coverage::LlvmCovPlaceholder && covJob) {
                    arg += covTools.llvm_cov;
                } else if (s.text.starts_with("coverage.workspace:") && covJob) {
                    // The workspace of the compile that wrote a notes file (DSL-022).
                    if (auto it = req.coverage_workspaces.find(s.text.substr(19)); it != req.coverage_workspaces.end()) arg += it->second;
                } else if (s.text.starts_with("host.") && hosts.contains(s.text.substr(5))) {
                    arg += hosts.at(s.text.substr(5)).exe;
                } else if (s.text == docs::TimestampPlaceholder && !doxygenTimestamp.empty()) {
                    arg += doxygenTimestamp;  // DOCS-002 rule 3
                } else if (s.text == cxx::LtoArchiver) {
                    res.error = std::format("{}: the toolchain has no {} beside {}, which archives the objects of cxx.lto = true (CXX-013)", req.name,
                                            t.spec.kind == "clang" ? "llvm-ar" : "gcc-ar", t.spec.cxx);
                    return false;
                } else if (s.text == cxx::ObjcopyPlaceholder || s.text == cxx::DsymutilPlaceholder || s.text == cxx::StripPlaceholder) {
                    // Checked before any job runs, unless the job runs
                    // where it wasn't (CXX-015 rule 9).
                    const std::string prog = s.text == cxx::ObjcopyPlaceholder ? (t.spec.kind == "clang" ? "llvm-objcopy" : "objcopy")
                                             : s.text == cxx::DsymutilPlaceholder ? "dsymutil"
                                                                                  : "strip";
                    res.error = std::format("{}: the toolchain of the configuration \"{}\" has no {} on {}, which cxx.split_debug needs (CXX-015)", req.name,
                                            req.config ? req.config->name : std::string(), prog, machineName());
                    return false;
                } else if (s.text == cxx::RcPlaceholder) {
                    // Checked before any job runs, unless the job runs
                    // where it wasn't (CXX-017 rule 10).
                    res.error = std::format("{}: the toolchain of the configuration \"{}\" has no {} on {}, which compiles Windows resources (CXX-017)",
                                            req.name, req.config ? req.config->name : std::string(), cxx::ResourceCompilerName(t.spec.kind),
                                            machineName());
                    return false;
                } else if (s.text == "toolchain.scan_deps") {
                    res.error = std::format("{}: the toolchain has no clang-scan-deps beside {}, which scans for C++20 modules", req.name,
                                            t.spec.cxx);
                    return false;
                } else {
                    res.error = std::format("{}:{}:{}: the placeholder ${{{}}} isn't supported yet", job.file, job.pos.line, job.pos.col, s.text);
                    return false;
                }
                break;
            }
        }
        return true;
    };
    // An argument that names the list of libraries of a rule.cmake or
    // rule.meson task with pkgconfig, as its archive artifact does, after
    // the text before it (such as --ldflag=): its files, its own -L
    // directories, its other -l names and its other flags, in place of the
    // list (CMAKE-001, MESON-001). They are the producing job's, whose
    // fingerprint the job's covers.
    auto libraries = [&](const dsl::Value& a) -> std::optional<std::vector<std::string>> {
        if (a.segments.empty()) return std::nullopt;
        const dsl::Segment& last = a.segments.back();
        if (last.kind != dsl::Segment::Kind::path || last.producer.empty() || filepath::Base(last.text).str() != pkgconfig::LibsFile) return std::nullopt;
        std::string prefix;
        for (std::size_t k = 0; k + 1 < a.segments.size(); ++k) {
            if (a.segments[k].kind != dsl::Segment::Kind::text) return std::nullopt;
            prefix += a.segments[k].text;
        }
        dsl::Value list = dsl::Value::String("");
        list.segments.push_back(last);
        std::string file;
        if (!expand(list, file)) return std::nullopt;
        // Where the sandbox shows it, on this machine: the native modes'
        // jobs see their dependencies at a fixed path.
        if (native && file.starts_with(std::string(cmake::native::DepsDir) + "/")) file = slash(slash(stage, "deps"), file.substr(std::strlen(cmake::native::DepsDir) + 1));
        auto text = readWhole(onHost(file));
        auto decoded = text ? pkgconfig::DecodeLibraries(*text) : std::variant<pkgconfig::Libraries, std::string>(std::string("it can't be read"));
        if (auto* e = std::get_if<std::string>(&decoded)) {
            res.error = std::format("{}: the list of libraries {} of {}: {}", req.name, last.text, last.producer, *e);
            return std::nullopt;
        }
        const auto& l = std::get<pkgconfig::Libraries>(decoded);
        auto path = [&](const std::string& p) {
            dsl::Value v = dsl::Value::String("");
            v.segments.push_back(dsl::Segment{dsl::Segment::Kind::path, p, last.producer});
            std::string s;
            expand(v, s);
            return s;
        };
        std::vector<std::string> out;
        for (const auto& f : l.files) out.push_back(prefix + path(f));
        for (const auto& d : l.libdirs) out.push_back(prefix + "-L" + path(d));
        for (const auto& n : l.libs) out.push_back(prefix + "-l" + n);
        for (const auto& f : l.flags) out.push_back(prefix + f);
        return out;
    };
    // A compile's cflags of its system libraries' pkg-config modules before
    // its flags, in dependency order (CXX-002 rule 5, PKGCONFIG-002 rule 3);
    // a link's libs after its own, inside its link group (CXX-004 rule 14),
    // before its ldflags.
    moduleFlags.insert(moduleFlags.end(), moduleOtherCflags.begin(), moduleOtherCflags.end());
    std::size_t moduleAt = job.run.size();
    bool moduleGroup = false;
    auto countOf = [&](const char* field) -> std::size_t {
        auto it = job.fields.find(field);
        return it == job.fields.end() ? 0 : it->second.items.size();
    };
    if (!moduleFlags.empty() && (job.kind == "cxx.compile" || job.kind == "cxx.scan" || job.kind == "cxx.pch" || tidyJob)) {
        if (auto at = cxx::FlagsAt(job.kind, job.run.Get(), countOf("flags"))) moduleAt = *at;
    } else if (!moduleFlags.empty() && job.kind == "cxx.link") {
        // The link's own arguments, before the steps that split its
        // program's debug information (CXX-015).
        std::span<const dsl::Value> linkRun = job.run.Get();
        if (!job.steps.empty()) linkRun = linkRun.first(std::min(linkRun.size(), job.steps.front().second));
        if (auto at = cxx::LinkLibsAt(linkRun, countOf("ldflags"))) {
            moduleAt = at->at;
            moduleGroup = !at->grouped && cxx::LinkGroups(t.spec.kind, req.config ? req.config->attrs.at("os").Plain() : std::string());
        }
    }
    auto addModuleFlags = [&] {
        if (moduleGroup) spec.argv.push_back(cxx::StartGroup);
        for (const auto& f : moduleFlags) spec.argv.push_back(f);
        if (moduleGroup) spec.argv.push_back(cxx::EndGroup);
    };
    // A cxx.tidy job's arguments that stand for several (CXX-010): the
    // options that report only the files of its source's workspace, which
    // it sees at root, and override the .clang-tidy files' HeaderFilterRegex
    // (rule 5); and where the toolchain's target and system include
    // directories go, filled in once known (rule 3).
    std::optional<std::size_t> tidySystemAt;
    auto tidyArg = [&](const dsl::Value& a) -> std::optional<std::string> {
        if (!tidyJob || a.segments.size() != 1 || a.segments[0].kind != dsl::Segment::Kind::placeholder) return std::nullopt;
        return a.segments[0].text;
    };
    auto regexQuoted = [](const std::string& p) {
        std::string q;
        for (char ch : p) {
            if (std::string_view(".^$|()[]{}*+?\\").find(ch) != std::string_view::npos) q += '\\';
            q += ch;
        }
        return q;
    };
    // Where each step of a command of several steps starts in its
    // arguments, which an argument left out or standing for several moves.
    std::vector<std::size_t> stepAt;
    std::set<std::size_t> stepStarts;
    {
        std::size_t from = 0;
        for (const auto& [name, count] : job.steps) {
            stepStarts.insert(from);
            from += count;
        }
    }
    std::size_t runAt = 0;
    for (const dsl::Value& a : runArgs) {
        const std::size_t k = runAt++;
        if (k == moduleAt) addModuleFlags();
        if (stepStarts.contains(k)) stepAt.push_back(spec.argv.size());
        if (auto p = tidyArg(a); p && *p == cxx::TidyHeadersPlaceholder) {
            const std::string ws = regexQuoted(normal(root));
            spec.argv.push_back("--header-filter=^" + ws + "/");
            // The workspaces it includes, below its own, aren't its own (DSL-022).
            std::string excluded;
            for (const auto& w : req.included_workspaces) excluded += (excluded.empty() ? "" : "|") + regexQuoted(w);
            if (!excluded.empty()) spec.argv.push_back("--exclude-header-filter=^" + ws + "/(" + excluded + ")/");
            continue;
        }
        if (auto p = tidyArg(a); p && *p == cxx::TidySystemPlaceholder) {
            tidySystemAt = spec.argv.size();
            continue;
        }
        if (auto list = libraries(a)) {
            for (auto& x : *list) spec.argv.push_back(std::move(x));
            continue;
        }
        // An installed msvc's include and library directories (CXX-009
        // rule 4, CXX-004 rule 10).
        if (a.segments.size() == 1 && a.segments[0].kind == dsl::Segment::Kind::placeholder &&
            (a.segments[0].text == cxx::MsvcInstalledIncludes || a.segments[0].text == cxx::MsvcInstalledLibpaths)) {
            if (t.spec.kind != "msvc") {
                res.error = std::format("{}: the job names an installed msvc's directories, but its toolchain is {}", req.name, t.spec.kind);
                return res;
            }
            const bool includes = a.segments[0].text == cxx::MsvcInstalledIncludes;
            for (const auto& d : includes ? t.spec.include_dirs : t.spec.library_dirs) spec.argv.push_back((includes ? "/I" : "/LIBPATH:") + d);
            continue;
        }
        if (res.error) return res;
        std::string arg;
        if (!expand(a, arg)) return res;
        if (std::exchange(dropArg, false)) continue;
        spec.argv.push_back(std::move(arg));
    }
    if (moduleAt == job.run.size()) addModuleFlags();
    // A rust job that cross-compiles: the host triple and the C driver of
    // the host configuration's toolchain, cargo's linker for it (RUST-001
    // rule 8), among the helper's options, before its "--".
    if (hostLinker) {
        auto dashes = std::find(spec.argv.begin(), spec.argv.end(), std::string("--"));
        spec.argv.insert(dashes, {"--host=" + rt->host, "--host-linker=" + hostLinker->spec.cc});
    }
    // The files it reads that Jolt writes, in its temp directory (CXX-006);
    // a meson.configure job's native file in its build directory, so that
    // its import job reads it (MESON-002).
    const std::string filesDir = job.kind == "meson.configure" ? slash(slash(stage, "out"), "build") : slash(stage, "tmp");
    for (const auto& [name, lines] : job.files) {
        std::string text;
        for (const auto& l : lines) {
            std::string line;
            if (!expand(l, line)) return res;
            text += line + "\n";
        }
        // The staging directory's paths as the job sees them (SANDBOX-001
        // rule 18).
        text = inJob(text);
        // The directories Jolt's pkg-config searches (PKGCONFIG-001).
        if (name == pkgconfig::PathFile && pkgconfigJob) {
            writeText(slash(slash(stage, "pkgconfig"), "path"), text);
            continue;
        }
        writeText(slash(filesDir, name), text);
        // rule.autotools's wrappers of the Perl programs autoreconf runs
        // (PERL-001 rule 10).
        if (autotools::IsPrimitive(job.kind)) {
            for (const auto& [program, variable] : autotools::PerlPrograms()) {
                if (name == autotools::WrapperFile(program)) os::Chmod(slash(filesDir, name), 0755);
            }
        }
    }
    // jolt compdb: the compile's command as its entry names it, before the
    // job's paths replace the staging directory's (IDE-002).
    std::vector<std::string> compdbArgv;
    if (req.compdb) compdbArgv = spec.argv;
    spec.env = sandbox::JobEnvironment(path, slash(stage, "home"), slash(stage, "tmp"));
    // Inside an image, its ENV first (SANDBOX-008); then, as for every job,
    // the declared variables and those dependencies export, over it.
    if (image) {
        spec.env = rootEnvironment(*image, slash(stage, "home"), slash(stage, "tmp"));
        spec.env.front().second = path;
    }
    // rule.ninja's jobs: CC, CXX and AR, the toolchain's, and the task's
    // ninja.env (NINJA-001 rules 2 and 4).
    if (ninjaJob) {
        spec.env.emplace_back("CC", t.spec.cc);
        spec.env.emplace_back("CXX", t.spec.cxx);
        spec.env.emplace_back("AR", t.spec.ar);
        if (auto it = job.fields.find("env"); it != job.fields.end()) {
            for (const auto& [k, v] : it->second.entries) {
                std::erase_if(spec.env, [&](const auto& kv) { return kv.first == k; });
                spec.env.emplace_back(k, v.Plain());
            }
        }
    }
    for (const auto& name : req.env) {
        if (image) std::erase_if(spec.env, [&](const auto& kv) { return kv.first == name; });
        if (req.env_values) {
            if (auto it = req.env_values->find(name); it != req.env_values->end()) spec.env.emplace_back(name, it->second);
        } else if (auto [v, set] = os::LookupEnv(name); set) {
            spec.env.emplace_back(name, v.str());
        }
    }
    // A Nix toolchain's variables (CXX-005).
    if (t.nix) {
        for (const auto& kv : t.nix->vars) spec.env.push_back(kv);
    }
    // A job that uses perl gets none of the machine's variables that change
    // what perl loads; with modules, the library directory is on @INC
    // ahead of the core library directories (PERL-001 rules 2 and 8).
    if (plt) {
        for (const auto& v : ident::PerlEnvironmentVariables()) {
            std::erase_if(spec.env, [&](const auto& kv) { return kv.first == v; });
        }
        if (!perlLib.empty()) spec.env.emplace_back("PERL5LIB", perlLib);
    }
    // A job that uses the dotnet toolchain runs with DOTNET_ROOT, without
    // telemetry or the first-run banner, and with no DOTNET_, NUGET_ or
    // MSBUILD variable of the machine (DOTNET-001 rule 3).
    if (dt) {
        std::erase_if(spec.env, [](const auto& kv) { return ident::DotnetMachineVariable(kv.first); });
        // A dotnet.bin job of an SDK a task provides may read none of it
        // (DOTNET-001 rule 4).
        if (!dt->root.empty()) spec.env.emplace_back("DOTNET_ROOT", dt->root);
        spec.env.emplace_back("DOTNET_CLI_TELEMETRY_OPTOUT", "1");
        spec.env.emplace_back("DOTNET_NOLOGO", "1");
    }
    // A go job's helper reads the Go build caches in place through
    // GOCACHEPROG with a go of 1.24 or later, and copies them otherwise
    // (GO-001 rule 9): it gets the toolchain's version, which its identity
    // covers.
    if (gt) spec.env.emplace_back(golang::VersionVariable, gt->version);
    // A job that uses the JDK gets none of the machine's variables that
    // change what its programs do, and JAVA_HOME set to its home (JAVA-001
    // rule 2).
    if (javaJob || toolJava) {
        for (const auto& v : ident::JavaEnvironmentVariables()) {
            std::erase_if(spec.env, [&](const auto& kv) { return kv.first == v; });
        }
        if (!javaHome.empty()) spec.env.emplace_back("JAVA_HOME", javaHome);
    }
    // A job that runs node gets none of the machine's variables that change
    // what node and npm do; one that runs install scripts gets CC, CXX and
    // AR from the C/C++ toolchain and npm_config_nodedir, node's prefix,
    // whose include/node node-gyp builds against (NODE-001 rule 8).
    if (nodeJob) {
        std::erase_if(spec.env, [](const auto& kv) { return ident::NodeEnvironmentVariable(kv.first); });
        if (!nodeOnly) {
            for (const char* v : {"CC", "CXX", "AR"}) std::erase_if(spec.env, [&](const auto& kv) { return kv.first == v; });
            spec.env.emplace_back("CC", t.spec.cc);
            spec.env.emplace_back("CXX", t.spec.cxx);
            spec.env.emplace_back("AR", t.spec.ar);
            spec.env.emplace_back("npm_config_nodedir", nodePrefix);
        }
    }
    // A listing's instrumented clang program writes its data where nothing
    // keeps them (COVERAGE-001).
    if (job.kind == "googletest.list" && covField) spec.env.emplace_back("LLVM_PROFILE_FILE", std::string(coverage::DataDir) + "/list-%p.profraw");
    // A program built with sanitizers stops at their first report, which
    // fails its job (CXX-011 rule 5).
    for (const auto& kv : cxx::googletest::SanitizerEnvironment(cxx::googletest::SanitizersOf(job), req.config ? req.config->attrs.at("os").Plain() : std::string())) {
        std::erase_if(spec.env, [&](const auto& x) { return x.first == kv.first; });
        spec.env.push_back(kv);
    }
    // rule.mkdocs's and rule.doxygen's jobs date what they write
    // 1970-01-01, and MkDocs's Python hashes with a fixed seed (DOCS-001
    // rule 5, DOCS-002 rule 6).
    if (docs::IsPrimitive(job.kind)) {
        std::erase_if(spec.env, [](const auto& kv) { return kv.first == "SOURCE_DATE_EPOCH" || kv.first == "PYTHONHASHSEED"; });
        spec.env.emplace_back("SOURCE_DATE_EPOCH", "0");
        if (docs::IsMkdocs(job.kind)) spec.env.emplace_back("PYTHONHASHSEED", "0");
    }
    // configure reads no config.site of the machine (AUTOTOOLS-001 rule 4).
    if (autotools::IsPrimitive(job.kind)) {
        std::erase_if(spec.env, [](const auto& kv) { return kv.first == "CONFIG_SITE"; });
        spec.env.emplace_back("CONFIG_SITE", "/dev/null");
    }
    // Exported variables: = sets; += entries, earlier dependencies first,
    // go before the variable's other value, PATH's included (DSL-016).
    auto substitute = [&](const dsl::Value& v, const std::string& rootDir) {
        std::string out;
        for (const auto& seg : v.segments) {
            if (seg.kind == dsl::Segment::Kind::placeholder && seg.text == "root") out += slash(slash(stage, "deps"), rootDir);
            else out += seg.text;
        }
        return out;
    };
    // Those of the exporting task instances that from takes, or all.
    auto exportTo = [&](std::vector<std::pair<std::string, std::string>>& env, const std::function<bool(const ExportedEnv&)>& from) {
        std::map<std::string, std::vector<std::string>> prepend;
        std::vector<std::string> order;
        for (const auto& x : req.exported_env) {
            if (from && !from(x)) continue;
            if (x.op == "=") {
                std::erase_if(env, [&](const auto& kv) { return kv.first == x.name; });
                env.emplace_back(x.name, substitute(x.values.at(0), x.root));
                continue;
            }
            if (!prepend.contains(x.name)) order.push_back(x.name);
            for (const auto& v : x.values) prepend[x.name].push_back(substitute(v, x.root));
        }
        for (const auto& name : order) {
            std::string joined;
            // The OS's list separator, ';' on Windows (as PATH above).
            const std::string sep(1, gopp::filepath::ListSeparator);
            for (const auto& e : prepend[name]) joined += (joined.empty() ? "" : sep) + e;
            auto it = std::find_if(env.begin(), env.end(), [&](const auto& kv) { return kv.first == name; });
            if (it == env.end()) env.emplace_back(name, joined);
            else it->second = it->second.empty() ? joined : joined + sep + it->second;
        }
    };
    exportTo(spec.env, {});
    // Commands don't create the directories of their outputs.
    // (Only the parent of an output directory: the command creates the
    // directory itself, DSL-008.)
    for (const auto& o : job.outputs) {
        std::string p = slash(slash(stage, "out"), o.ends_with("/") ? o.substr(0, o.size() - 1) : o);
        os::MkdirAll(parentPath(p), 0777);
        // protoc writes into a directory that exists: rule.protobuf.rust's
        // rust/, where its plugins write a file per protobuf package
        // (PROTO-003); and flatc too, into cpp/ and rust/ (FLATBUF-001).
        if (o.ends_with("/") && (protobuf::IsPrimitive(job.kind) || flatbuffers::IsPrimitive(job.kind))) os::MkdirAll(p, 0777);
    }
    // The directory of the recipe that defines its task (CXX-001); the build
    // directory for the jobs of rule.cmake's native mode (CMAKE-002).
    spec.cwd = ninjaJob && !ninjaBuild.empty() ? ninjaBuild : native ? std::string(cmake::native::BuildDir) : normal(slash(root, req.task_dir));
    // A lint.run job runs in the root of the task's workspace, where its
    // files are named relative to it (LINT-001 rule 3).
    if (lintJob) spec.cwd = normal(root);
    // doxygen runs in its Doxyfile's directory (DOCS-002 rule 3).
    if (doxygenJob && job.fields.contains("doxyfile")) {
        const dsl::Value& field = job.fields.at("doxyfile");
        dsl::Value at = dsl::Value::String("");
        at.segments.push_back(dsl::Segment{dsl::Segment::Kind::path, field.text, field.producer});
        std::string doxyfile;
        if (!expand(at, doxyfile)) return res;
        spec.cwd = parentPath(doxyfile);
    }
    spec.tmp = slash(stage, "tmp");
    spec.home = slash(stage, "home");
    spec.scratch = slash(stage, "scratch");
    if (image) spec.root = image->fs.rootfs;  // SANDBOX-008
    // helm and kustomize read no configuration of the machine: their homes
    // are empty directories of the job (K8S-002 rule 3, K8S-003 rule 3).
    // kustomize builds in the root of the task's workspace; helm renders
    // a chart whose dependencies are staged from a copy of it in ${tmp}
    // (K8S-005 rule 8).
    if (k8sJob) {
        if (job.kind == "kustomize.build") spec.cwd = normal(root);
        if (job.kind == "helm.template") {
            for (const auto& [k, sub] : {std::pair<const char*, const char*>{"HELM_CACHE_HOME", "cache"}, {"HELM_CONFIG_HOME", "config"}, {"HELM_DATA_HOME", "data"}}) {
                const std::string dir = slash(slash(slash(stage, "home"), ".helm"), sub);
                os::MkdirAll(dir, 0777);
                std::erase_if(spec.env, [&](const auto& kv) { return kv.first == k; });
                spec.env.emplace_back(k, dir);
            }
        }
        if (auto st = job.fields.find(k8s::StagedField); st != job.fields.end() && !st->second.entries.empty()) {
            const dsl::Value& chart = job.fields.at("chart");
            const std::string copy = slash(slash(stage, "tmp"), k8s::ChartCopy);
            auto copyTree = [&](const std::string& from, const std::string& to) -> std::optional<std::string> {
                std::vector<std::string> files;
                if (auto err = treeEntries(from, from, false, files)) return std::format("{}: {}", from, errText(err));
                for (const auto& f : files) {
                    if (!isRegular(slash(from, f))) continue;
                    auto [data, rerr] = os::ReadFile(slash(from, f));
                    if (rerr) return std::format("{}: {}", slash(from, f), errText(rerr));
                    os::MkdirAll(parentPath(slash(to, f)), 0777);
                    if (auto werr = os::WriteFile(slash(to, f), data, 0644)) return std::format("{}: {}", slash(to, f), errText(werr));
                }
                return std::nullopt;
            };
            if (auto e = copyTree(slash(root, chart.text), copy)) {
                res.error = std::format("{}: can't copy the chart: {}", req.name, *e);
                return res;
            }
            const dsl::Value* dirs = job.fields.contains(k8s::StagedDirsField) ? &job.fields.at(k8s::StagedDirsField) : nullptr;
            for (const auto& [at, v] : st->second.entries) {
                if (at.ends_with("/")) {
                    std::string from;
                    if (dirs) {
                        for (const auto& [k, d] : dirs->entries) {
                            if (k == at) from = d.Plain();
                        }
                    }
                    if (auto e = copyTree(slash(root, from), slash(copy, at.substr(0, at.size() - 1)))) {
                        res.error = std::format("{}: can't stage {}: {}", req.name, at, *e);
                        return res;
                    }
                    continue;
                }
                os::MkdirAll(parentPath(slash(copy, at)), 0777);
                if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(v.producer)), v.text, slash(copy, at))) {
                    res.error = std::format("{}: can't stage {}: {}", req.name, at, *e);
                    return res;
                }
            }
        }
    }

    // Its secrets, as JOLT_SECRET_<NAME> and as secrets/<name> in its temp
    // directory, readable only by the job (SANDBOX-007).
    if (!secrets.empty() && !req.compdb) {
        std::string dir = slash(slash(stage, "tmp"), "secrets");
        os::MkdirAll(dir, 0777);
        os::Chmod(dir, 0700);
        for (const auto& [name, value] : secrets) {
            std::string file = slash(dir, name);
            auto [f, err] = os::OpenFile(file, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
            if (!err) {
                err = f->Write(gopp::as_bytes(value)).second;
                if (auto cerr = f->Close(); !err) err = cerr;
            }
            if (err) {
                res.error = std::format("{}: can't give the job its secret {}: {}", req.name, name, errText(err));
                return res;
            }
            std::erase_if(spec.env, [&](const auto& kv) { return kv.first == SecretVariable(name); });
            spec.env.emplace_back(SecretVariable(name), value);
        }
    }

    // Its staging time: before it asked for its CPUs, and since it got
    // them (ENGINE-006).
    const auto stagedFor = stagedBefore + (std::chrono::steady_clock::now() - cpusGranted);
    // A job the build's stop cancelled while it was staged never starts
    // its command (ENGINE-003 rule 14).
    if (abandoned()) {
        res.cancelled = true;
        return res;
    }
    staging.reset();
    // The jobserver, for make and other jobserver clients inside the job:
    // in neither fingerprint nor the job's declared environment
    // (ENGINE-005, IDENT-INV-001). Not on Windows, where the job's
    // AppContainer has its own namespace of named objects, in which the
    // semaphore's name finds nothing: the job gets no MAKEFLAGS for it
    // (ENGINE-005 rule 23).
#if defined(_WIN32)
    if (jobserver_) std::erase_if(spec.env, [](const auto& kv) { return kv.first == "MAKEFLAGS"; });
#else
    if (jobserver_) {
        spec.mounts.push_back({jobserver_->Path(), true});
        std::erase_if(spec.env, [](const auto& kv) { return kv.first == "MAKEFLAGS"; });
        spec.env.emplace_back("MAKEFLAGS", "--jobserver-auth=fifo:" + jobserver_->Path());
    }
#endif
    spec.cpus = grant.Cpus();
    for (auto& a : spec.argv) {
        for (std::size_t at; (at = a.find(cpusMarker)) != std::string::npos;) {
            a.replace(at, std::strlen(cpusMarker), std::to_string(grant.Cpus().size()));
        }
    }

    // What the job sees of its staging directory, at fixed paths
    // (SANDBOX-001 rule 18).
    for (auto& a : spec.argv) a = inJob(a);
    for (auto& kv : spec.env) kv.second = inJob(kv.second);
    spec.cwd = inJob(spec.cwd);
    for (auto& m : spec.mounts) {
        if (!m.at.empty()) m.at = inJob(m.at);
        else if (std::string at = inJob(m.path); at != m.path) m.at = at;
    }
    {
        std::set<std::pair<std::string, std::string>> shown;
        std::erase_if(spec.mounts, [&](const sandbox::Mount& m) { return !shown.insert({m.path, m.at.empty() ? m.path : m.at}).second; });
    }
    spec.tmp_at = atFixed ? inJob(spec.tmp) : std::string();
    spec.home_at = atFixed ? inJob(spec.home) : std::string();
    // Reading what it can't of the workspace, the local cache or the
    // user's home is a violation (SANDBOX-001 rules 6 and 7).
    spec.watched = {root_, cache_.Dir()};
    if (auto [home, herr] = os::UserHomeDir(); !herr && !home.empty()) spec.watched.push_back(home.str());
    // jolt compdb: the compile's entry, its files named where they are
    // placed below .jolt/compdb, instead of running it (IDE-002). A gcc or
    // clang toolchain from a task reports its target and system include
    // directories in a sandboxed job of its own, never outside one (rule 7).
    // A gcc or clang toolchain from a task reports its target and system
    // include directories in a sandboxed job of its own, never outside one:
    // for jolt compdb (IDE-002 rule 7), and for a cxx.tidy job (CXX-010
    // rule 3). False, with res saying why, if it can't.
    auto reportTaskToolchain = [&]() -> bool {
        if (!req.task_toolchain || (req.task_toolchain->kind != "gcc" && req.task_toolchain->kind != "clang")) return true;
        const TaskToolchain& tt = *req.task_toolchain;
        // Its environment: the sandbox's, with the toolchain's
        // directories as PATH, and what the toolchain task exports.
        std::string tcPath;
        for (const auto& b : t.bin_dirs) tcPath += (tcPath.empty() ? "" : std::string(1, gopp::filepath::ListSeparator)) + b;
        std::vector<std::pair<std::string, std::string>> env = sandbox::JobEnvironment(tcPath, slash(stage, "home"), slash(stage, "tmp"));
        auto fromToolchainTask = [&](const ExportedEnv& x) { return x.instance == tt.task; };
        exportTo(env, fromToolchainTask);
        for (auto& kv : env) kv.second = inJob(kv.second);
        std::vector<const ExportedEnv*> exported;
        for (const auto& x : req.exported_env) {
            if (fromToolchainTask(x)) exported.push_back(&x);
        }
        auto report = taskToolchainReport(req, t, spec, env, exported, stage, inJob, fromJob);
        if (auto* e = std::get_if<std::string>(&report)) {
            res.error = std::format("{}: the toolchain of the task \"{}\": {}", req.name, tt.task, *e);
            return false;
        }
        const auto& rep = std::get<TaskToolchainReport>(report);
        t.spec.target = rep.target;
        t.spec.include_dirs = rep.cxx_include_dirs;
        t.spec.c_include_dirs = rep.c_include_dirs;
        return true;
    };
    if (req.compdb) {
        if (!reportTaskToolchain()) return res;
        if (depfileEdge && srcdir && compdbArgv.size() == 3) {
            res.compdb = compdbEdgeEntry(req, job, root, stage, compdbArgv[2], *srcdir, configured, compdbStaged, cache_, t.spec, root_,
                                         image ? image->fs.rootfs : std::string());
        } else {
            res.compdb = compdbEntry(req, job, root, stage, compdbArgv, normal(slash(root, req.task_dir)), views, compdbStaged, cache_,
                                     atFixed ? JobDir : "", t.spec, root_, image ? image->fs.rootfs : std::string());
        }
        return res;
    }
    // A cxx.tidy job's clang-tidy reads the toolchain's headers, not the
    // host's: the target its driver reports, -nostdlibinc, and its system
    // include directories of the source's language, in its search order
    // (CXX-010 rule 3, IDE-002 rule 7).
    if (tidySystemAt) {
        if (!reportTaskToolchain()) return res;
        std::vector<std::string> added;
        if (!t.spec.target.empty()) added.push_back("--target=" + t.spec.target);
        added.push_back("-nostdlibinc");
        for (const auto& d : job.language == "c" ? t.spec.c_include_dirs : t.spec.include_dirs) {
            added.push_back("-isystem");
            added.push_back(inJob(d));
        }
        spec.argv.insert(spec.argv.begin() + static_cast<std::ptrdiff_t>(*tidySystemAt), added.begin(), added.end());
    }
    // An executable that a toolchain from a task built and that starts a
    // command: the loader that starts it, the toolchain's own if its
    // sysroot has it, and the directories its libraries are searched in
    // first, its own and the toolchain's run-time library directories, by
    // the executable's path in the job (DSL-034 rules 4 to 7). Inside an
    // image, the image's loader and libraries serve (SANDBOX-008).
    std::map<std::string, std::vector<std::string>> loaders;
    for (const auto& [at, producer] : startable) {
        if (image) break;
        const RunToolchain& rt = req.run_toolchains.at(producer);
        const std::string exe = onHost(at);
        auto interp = ident::Interpreter(exe);
        if (!interp) continue;  // static, or not ELF (rule 9)
        std::set<std::string> artifact;  // where the toolchain artifact is staged
        auto stagedOf = [&](const dsl::Value& v) {
            const std::string dir = slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer)));
            artifact.insert(dir);
            return slash(dir, v.text);
        };
        const std::string cxx = stagedOf(rt.cxx);
        const std::string sysroot = rt.sysroot ? stagedOf(*rt.sysroot) : std::string();
        // The toolchain's loader, at the path the executable names below
        // the sysroot, or the one it names on the machine (rule 4).
        std::string loader = *interp;
        const bool own = !sysroot.empty() && isRegular(onHost(sysroot + *interp));
        if (own) loader = sysroot + *interp;
        std::vector<std::string> dirs{parentPath(at)};
        auto add = [&](const std::string& d) {
            if (std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
        };
        for (const auto& v : rt.runtime_libpaths) {
            const std::string d = normal(stagedOf(v));
            if (!isDirectory(onHost(d))) {
                res.error = std::format("{}: runtime_libpaths of the export toolchain of the task \"{}\" names \"{}\", which isn't a directory in its "
                                        "toolchain artifact",
                                        req.name, rt.task, v.text);
                return res;
            }
            add(d);
        }
        std::string key = own ? "own" : "machine";
        for (const dsl::Value* v : {&rt.cxx, rt.sysroot ? &*rt.sysroot : nullptr}) {
            if (v) key += "\n" + ident::Hex(req.producers.at(v->producer)) + "\n" + v->text;
        }
        auto reported = toolchainLibraryDirs(key, spec, cxx, sysroot, stage, inJob, fromJob);
        if (auto* e = std::get_if<std::string>(&reported)) {
            res.error = std::format("{}: the toolchain of the task \"{}\": {}", req.name, rt.task, *e);
            return res;
        }
        for (const auto& d : std::get<std::vector<std::string>>(reported)) {
            const bool inside = std::any_of(artifact.begin(), artifact.end(), [&](const std::string& a) { return !outside(relativeTo(d, a)); });
            if (!inside || !isDirectory(onHost(d))) continue;
            // The machine's loader never loads the sysroot's C library (rule 6).
            if (!own && !sysroot.empty() && !outside(relativeTo(d, normal(sysroot)))) continue;
            add(d);
        }
        // With the machine's loader and no directory of the toolchain,
        // nothing changes.
        if (!own && dirs.size() == 1) continue;
        if (!own && !isRegular(loader)) continue;  // the program fails as the kernel reports
        // What it loads of the machine, besides the toolchain artifact.
        std::vector<std::string> hostDirs;
        for (const auto& d : dirs) hostDirs.push_back(onHost(d));
        std::vector<std::string> libs = ident::SharedLibrariesWith(onHost(loader), hostDirs, exe);
        if (!own) libs.push_back(loader);
        for (const auto& lib : libs) {
            if (!outside(relativeTo(normal(lib), normal(cache_.Dir())))) continue;
            for (const std::string& m : {lib, canonical(lib)}) {
                if (m.empty() || viewed(m)) continue;
                if (std::none_of(spec.mounts.begin(), spec.mounts.end(), [&](const sandbox::Mount& x) { return x.path == m; })) {
                    spec.mounts.push_back(sandbox::Mount{m, false});
                }
            }
        }
        std::string path;
        for (const auto& d : dirs) path += (path.empty() ? "" : ":") + inJob(d);
        loaders[inJob(at)] = {inJob(loader), "--library-path", path, "--argv0", inJob(at)};
    }
    if (debug_) {
        std::string cmd, env, ro, rw;
        for (const auto& a : spec.argv) cmd += (cmd.empty() ? "" : " ") + a;
        for (const auto& [k, v] : spec.env) env += std::format("\n  {}={}", k, v);
        for (const auto& m : spec.mounts) (m.writable ? rw : ro) += "\n  " + m.path;
        // Never a secret's value (SANDBOX-007).
        debug(Redact(std::format("run {}\ncommand: {}\nworking directory: {}\nenvironment:{}\nreads:{}\nwrites:{}\n  {}\n  {}", req.name, cmd,
                                 spec.cwd, env, ro, rw, spec.tmp, spec.home),
                     secretValues));
    }
    // Its time limit (SANDBOX-003, DSL-014).
    spec.timeout = std::chrono::seconds(req.job ? req.job->resources.timeout : 3600);
    // A task's perl: its core library directories lie in its artifact,
    // which this job's sandbox shows (PERL-001 rule 12). The interpreter
    // reports them from its Config in the sandbox, before the commands, as
    // no program a task built runs outside one.
    if (perlTask && !perlArtifact.empty()) {
        if (auto e = checkTaskPerl(spec, inJob(perlExe), inJob(perlArtifact))) {
            const dsl::Toolchain* named = req.config ? req.config->PerlToolchain() : nullptr;
            res.error = std::format("{}: the perl toolchain of the task \"{}\" {}", req.name, named ? named->task : std::string("?"), *e);
            return res;
        }
    }
    if (req.started) req.started();
    if (req.command_started) req.command_started();
    auto start = std::chrono::steady_clock::now();
    // One command, or each step of the command in turn, in the same
    // directories; a failing step stops the job (CMAKE-001).
    std::vector<std::vector<std::string>> commands;
    if (job.steps.empty()) {
        commands.push_back(spec.argv);
    } else {
        for (std::size_t k = 0; k < stepAt.size(); ++k) {
            const std::size_t from = stepAt[k], to = k + 1 < stepAt.size() ? stepAt[k + 1] : spec.argv.size();
            // A step whose every argument is left out, as an msvc resource
            // job's preprocessing with rc.exe (CXX-017), doesn't run.
            if (from == to) continue;
            commands.emplace_back(spec.argv.begin() + static_cast<std::ptrdiff_t>(from), spec.argv.begin() + static_cast<std::ptrdiff_t>(to));
        }
    }
    sandbox::Result r;
    // What its commands wrote, each part on its stream (ENGINE-006 rules
    // 7, 8, 28 and 29), through one filter across its steps: its secrets'
    // values replaced by **** in its output and log, and in the output
    // stored with its artifact (SANDBOX-007); an msvc compile's
    // /showIncludes lines, which name the headers it read (IDENT-002 rule 5),
    // not shown, logged or stored (CXX-004 rule 12).
    const bool msvcCompile = (job.kind == "cxx.compile" || job.kind == "cxx.pch") && !runArgs.empty() && runArgs[0].segments.size() == 1 &&
                             runArgs[0].segments[0].kind == dsl::Segment::Kind::placeholder && runArgs[0].segments[0].text == cxx::MsvcCl;
    // A cxx.tidy job's clang-tidy summary lines, not shown, logged or
    // stored either (CXX-010 rule 6).
    OutputFilter filter(
        secretValues, msvcCompile || msvcDepsEdge,
        [&](std::string_view text, bool to_stderr) {
            if (req.output) req.output(text, to_stderr);
        },
        job.kind == "cxx.tidy", msvcDepsPrefix);
    spec.on_output = [&](std::string_view data, bool to_stderr) { filter.Write(data, to_stderr); };
    // helm's and kustomize's standard output is the manifests, which only
    // their standard error is shown with (K8S-002 rule 5, K8S-003 rule 5).
    std::string k8sStdout;
    if (k8sJob) {
        spec.on_output = [&](std::string_view data, bool to_stderr) {
            if (to_stderr) filter.Write(data, to_stderr);
            else k8sStdout.append(data);
        };
    }
    std::string failedStep;
    const auto limit = spec.timeout;
    // A test job's commands: its fixtures' setup tests, the test, their
    // cleanup tests, each in its own directory and environment and judged
    // as ctest or meson test would (CMAKE-003 rules 4 to 6, MESON-003 rules
    // 4 and 5).
    std::optional<cmake::testrun::Spec> testSpec;
    if (testJob) testSpec = cmake::testrun::SpecOf(job);
    std::string stepOut, stepStdout, testOutput, testWhy;
    cmake::testrun::Result testResult = cmake::testrun::Result::passed;
    bool setupFailed = false;
    double testSeconds = 0;
    const auto baseEnv = spec.env;
    const std::string baseCwd = spec.cwd;
    if (testJob) {
        if (!testSpec) {
            testSpec.emplace();
            testSpec->error = "its spec can't be read";
        }
        if (!testSpec->error.empty()) commands.clear();
        spec.on_output = [&](std::string_view data, bool to_stderr) {
            stepOut.append(data);
            if (!to_stderr) stepStdout.append(data);
            filter.Write(data, to_stderr);
        };
    }
    // A directory it sees whole is shown as the machine has it, read-only:
    // a place below it that the machine doesn't have there, which the
    // sandbox would have to make, can't be made. Such is the working
    // directory of a job on a worker, whose workspace holds the job's
    // files and nothing else. That directory's files are shown one by
    // one instead.
    // Something put below deps/ since its views' places were left to the
    // sandbox's root: the job sees the staging directory's deps/ after all.
    if (viewPlacesInRoot) {
        const std::string depsDir = slash(stage, "deps");
        if (auto [entries, derr] = os::ReadDir(depsDir); derr || !entries.empty()) {
            if (auto e = makeViewPlaces()) {
                res.error = *e;
                return res;
            }
            sandbox::Mount m{depsDir, false};
            if (std::string at = inJob(depsDir); at != depsDir) m.at = at;
            spec.mounts.push_back(std::move(m));
            viewPlacesInRoot = false;
        }
    }
    std::unordered_set<std::string> unwholed;
    auto unwhole = [&] {
        if (std::none_of(wholeSets.begin(), wholeSets.end(), [](const WholeSet& ws) { return ws.plan && !ws.plan->dirs.empty(); })) return;
        std::vector<std::string_view> places;
        places.reserve(spec.mounts.size() + 1);
        for (const auto& m : spec.mounts) places.push_back(m.at.empty() ? m.path : m.at);
        places.push_back(spec.cwd);
        std::sort(places.begin(), places.end());
        for (const auto& ws : wholeSets) {
            if (!ws.plan) continue;
            for (const auto& d : ws.plan->dirs) {
                if (unwholed.contains(d.path)) continue;
                const std::string prefix = d.path + "/";
                bool missing = false;
                for (auto it = std::lower_bound(places.begin(), places.end(), std::string_view(prefix)); it != places.end() && it->starts_with(prefix);
                     ++it) {
                    if (!exists(std::string(*it))) {
                        missing = true;
                        break;
                    }
                }
                if (!missing) continue;
                unwholed.insert(d.path);
                if (std::erase_if(spec.mounts, [&](const sandbox::Mount& m) { return m.at.empty() && !m.writable && m.path == d.path; }) == 0) continue;
                for (std::uint32_t i : d.files) spec.mounts.push_back(sandbox::Mount{ws.files[i], false});
            }
        }
    };
    for (std::size_t k = 0; k < commands.size(); ++k) {
        const cmake::testrun::Step* testStep = testJob && k < testSpec->steps.size() ? &testSpec->steps[k] : nullptr;
        if (testStep) {
            if (testStep->role == "test" && setupFailed) continue;
            spec.env = cmake::testrun::Environment(baseEnv, testSpec->tool, *testStep);
            spec.cwd = testStep->cwd.empty() ? baseCwd : testStep->cwd;
            // A working directory below the build directory is made there.
            const std::string bd = cmake::native::BuildDir;
            if (spec.cwd.starts_with(bd + "/")) os::MkdirAll(slash(slash(slash(stage, "out"), "build"), spec.cwd.substr(bd.size() + 1)), 0777);
            stepOut.clear();
            stepStdout.clear();
        }
        const auto stepStart = std::chrono::steady_clock::now();
        // autoreconf runs only if the copy of srcdir has no configure
        // (AUTOTOOLS-001 rule 4).
        if (job.kind == "autotools.configure" && !job.steps.empty() && job.steps[k].first == "autoreconf" &&
            isRegular(slash(slash(slash(stage, "out"), "build"), "configure"))) {
            continue;
        }
        spec.argv = commands[k];
        // Started by its toolchain's loader, with its libraries (DSL-034).
        if (!spec.argv.empty()) {
            if (auto l = loaders.find(spec.argv[0]); l != loaders.end()) spec.argv.insert(spec.argv.begin(), l->second.begin(), l->second.end());
        }
        if (limit) {
            auto left = *limit - std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            spec.timeout = std::max(left, std::chrono::milliseconds(1));
        }
        unwhole();
        r = sandbox::Run(spec);
        // A file added, while it ran, to a directory it saw whole is one
        // it may have read, which its fingerprint doesn't cover: as for a
        // file that changed (DIST-001), the job fails.
        for (const auto& ws : wholeSets) {
            if (!ws.plan) continue;
            if (auto dir = WholeDirs::Added(*ws.plan)) {
                wholeDirs_.Forget(*ws.plan);
                res.error = std::format("{}: {} changed during the build: a file was added to it while the job ran", req.name,
                                        relativeTo(*dir, normal(root)));
                return res;
            }
        }
        // configure's description of the machine in config.log
        // (autotools::IsPlatformProbe).
        if (autotools::IsPrimitive(job.kind)) {
            std::erase_if(r.violations, [](const sandbox::Violation& v) { return v.access == "execute" && autotools::IsPlatformProbe(v.target); });
        }
        if (testStep && !(r.timed_out || r.error || r.cancelled || !r.violations.empty() || !r.missing_emulators.empty())) {
            auto judged = cmake::testrun::Judge(testSpec->tool, *testStep, r.exit_code, stepOut, stepStdout);
            if (testStep->role == "setup" && judged.result == cmake::testrun::Result::failed && !setupFailed) {
                setupFailed = true;
                testWhy = std::format("the setup test \"{}\" of its fixtures failed: {}", testStep->name, judged.why);
            }
            if (testStep->role == "test") {
                testResult = judged.result;
                testWhy = judged.why;
                testOutput = stepOut;
                testSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - stepStart).count();
            }
            r.exit_code = 0;
            continue;
        }
        if (r.timed_out || r.error || r.exit_code != 0 || !r.violations.empty() || !r.missing_emulators.empty()) {
            if (!job.steps.empty()) failedStep = job.steps[k].first;
            break;
        }
    }
    // The test's result, in its report (CMAKE-003 rule 9, MESON-003 rule
    // 9), and as the job's exit status.
    if (testJob && !(r.timed_out || r.error || r.cancelled || !r.violations.empty() || !r.missing_emulators.empty())) {
        if (setupFailed) testResult = cmake::testrun::Result::failed;
        if (!testSpec->error.empty()) {
            testResult = cmake::testrun::Result::failed;
            testWhy = testSpec->error;
        }
        failedStep.clear();
        if (!job.outputs.empty()) {
            const std::string at = slash(slash(stage, "out"), job.outputs.front());
            os::MkdirAll(parentPath(at), 0777);
            writeText(at, cmake::testrun::TestReport(testSpec->tool, testSpec->test, testResult, testWhy, testOutput, testSeconds));
        }
        r.exit_code = testResult == cmake::testrun::Result::failed ? 1 : 0;
    }
    // meson test's own report (MESON-003 rule 8), also of a failed run.
    if (job.kind == "meson.test_all" && !r.cancelled && !job.outputs.empty()) {
        if (auto x = readWhole(slash(slash(stage, "out"), cmake::testrun::MesonJunit))) writeText(slash(slash(stage, "out"), job.outputs.front()), *x);
    }
    // ctest's report has a testsuite element at its root: within a
    // testsuites element, as the reports merged are (CMAKE-003 rule 9).
    if (job.kind == "cmake.test_all" && !r.cancelled && !job.outputs.empty()) {
        const std::string at = slash(slash(stage, "out"), job.outputs.front());
        if (auto x = readWhole(at); x && x->find("<testsuites") == std::string::npos) {
            std::size_t body = 0;
            if (x->starts_with("<?xml")) {
                body = x->find("?>");
                body = body == std::string::npos ? 0 : body + 2;
            }
            writeText(at, x->substr(0, body) + "\n<testsuites>" + x->substr(body) + "</testsuites>\n");
        }
    }
    filter.Close();
    if (req.command_ended) req.command_ended();
    // The manifests it wrote, checked as K8S-001 rule 4 says and published
    // as one stream, each document after a line ---.
    std::string k8sError;
    if (k8sJob && !r.cancelled && !r.timed_out && !r.error && r.exit_code == 0 && r.violations.empty() && !job.outputs.empty()) {
        auto objects = k8s::ReadObjects(k8sStdout, job.kind == "helm.template" ? "helm template's output" : "kustomize build's output");
        if (auto* e = std::get_if<std::string>(&objects)) k8sError = *e;
        else writeText(slash(slash(stage, "out"), job.outputs.front()), k8s::WriteStream(std::get<std::vector<k8s::Object>>(objects)));
    }
    // doxygen's XML records its configuration with the workspace's path
    // on this machine: written as /jolt/ws, it is the same on every machine
    // (DOCS-002 rule 6, CXX-001 rule 2).
    if (doxygenJob && !r.cancelled && !r.timed_out && r.exit_code == 0) {
        const std::string xml = slash(slash(stage, "out"), std::string(docs::DoxyfileXml));
        if (auto text = readWhole(xml)) writeText(xml, docs::WithFixedWorkspace(*text, root));
    }
    // What it produced of session artifacts, whether it succeeded or
    // failed, unless it was cancelled (ENGINE-016 rule 2).
    if (req.session_out && !r.cancelled) req.session_out(slash(stage, "out"));
    std::vector<sandbox::OutputPart> parts = filter.Emitted();
    std::vector<std::string> shownIncludes = filter.ShownIncludes();
    // Paths of the fixed workspace path point at the client's checkout
    // (ENGINE-006, CXX-001); the stored output keeps what the job printed.
    std::string stored = sandbox::JoinOutput(parts);
    for (auto& p : parts) {
        for (std::size_t at; (at = p.data.find("/jolt/ws/")) != std::string::npos;) p.data.replace(at, 8, root);
    }
    r.output = sandbox::JoinOutput(parts);
    // A failed configure step: its config.log after its output, the last
    // 100 lines shown and all of it in the job's log (AUTOTOOLS-001 rule 18).
    std::string logged = r.output;
    if (job.kind == "autotools.configure" && failedStep == "configure") {
        if (auto log = readWhole(slash(slash(slash(stage, "out"), "build"), "config.log"))) {
            const std::string sep = r.output.empty() || r.output.ends_with("\n") ? "" : "\n";
            logged = r.output + sep + "config.log:\n" + *log;
            const std::string tail = autotools::LastLines(*log, 100);
            const std::string shown = sep + (tail.size() == log->size() ? std::string("config.log:\n") : std::string("the last 100 lines of config.log:\n")) + tail;
            r.output += shown;
            sandbox::AppendOutput(parts, shown, false);
            sandbox::AppendOutput(res.added, shown, false);
        }
    }
    // A check job's answer (DSL-044 rule 6): a command that the compiler
    // or the linker rejected is an answer, not a failure. Its log holds its
    // source, its commands, what they printed and the answer (rule 9), and
    // so does its artifact, beside the answer; what the compiler printed
    // about a source it rejects is no output of the build.
    std::optional<cxx::CheckOutcome> checked;
    std::string lineName = req.name;
    if (checkJob && !(r.timed_out || r.error || r.cancelled || !r.violations.empty() || !r.missing_emulators.empty())) {
        auto field = [&](const char* n) { return job.fields.contains(n) ? job.fields.at(n).Plain() : std::string(); };
        cxx::Check c;
        c.language = field("language");
        c.function = field("function");
        if (auto it = job.fields.find("args"); it != job.fields.end()) {
            for (const auto& v : it->second.items) c.args.push_back(v.Plain());
        }
        checked = cxx::CheckAnswerOf(c, t.spec.kind, r.exit_code, stored, readWhole(slash(slash(stage, "tmp"), cxx::CheckObjectFile)));
        std::string text;
        for (const auto& [name, lines] : job.files) {
            text += name + ":\n";
            for (const auto& l : lines) text += "    " + l.Plain() + "\n";
        }
        for (std::size_t k = 0; k < commands.size(); ++k) {
            text += "command:";
            for (const auto& a : commands[k]) text += " " + a;
            text += "\n";
        }
        text += "output:\n" + r.output;
        if (!r.output.empty() && !r.output.ends_with("\n")) text += "\n";
        text += checked->error.empty() ? "result: " + checked->answer + "\n" : "no result: " + checked->error + "\n";
        logged = text;
        if (checked->error.empty()) {
            writeText(slash(slash(stage, "out"), cxx::CheckResultFile), checked->answer + "\n");
            writeText(slash(slash(stage, "out"), cxx::CheckLogFile), text);
            lineName += " = " + checked->answer;
            res.detail = "= " + checked->answer;
            r.exit_code = 0;
            failedStep.clear();
            r.output.clear();
            parts.clear();
            stored.clear();
        }
    }
    if (req.log_file) {
        os::MkdirAll(parentPath(*req.log_file), 0777);
        writeText(*req.log_file, logged);
    }
    std::string took = seconds(std::chrono::steady_clock::now() - start);
    if (req.after_failure) took += ", after a failure";  // ENGINE-018 rule 5
    // Its line, with its staging time at the verbose level (ENGINE-006).
    // r.output is parts, joined.
    auto jobLine = [&](const char* state, const std::string& output) {
        if (!job_lines_) return print_(report(state, lineName, took, output));
        job_lines_(report(state, lineName, took, ""), report(state, lineName, std::format("{}, staged in {}", took, seconds(stagedFor)), ""), parts,
                   std::string_view(state) == "succeeded");
    };
    // A cmake.edge job's errors also name its edge's description (CMAKE-002).
    const std::string who = description.empty() ? req.name : req.name + ": " + description;
    // What it tried that its sandbox forbids fails it, whatever its
    // command's exit code, and it publishes nothing (SANDBOX-001 rules 6,
    // 8 and 13).
    // A source that imports a header unit or the std module fails its scan
    // job, naming the import (CXX-006): from the scan result, or, as gcc's
    // scanner fails on a header unit, from the source's text.
    const bool scan = job.kind == "cxx.scan";
    auto unsupported = [&](const std::string& import) {
        const dsl::Value& src = job.fields.at("source");
        return std::format("{}: {} imports {}, which isn't supported yet: header units and the modules std and std.compat are a later addition", who,
                           src.text, import);
    };
    auto headerUnit = [&]() -> std::optional<std::string> {
        if (!scan || !job.fields.contains("source")) return std::nullopt;
        const dsl::Value& src = job.fields.at("source");
        std::string file = src.producer.empty() ? slash(root, src.text) : slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(src.producer))), src.text);
        auto text = readWhole(onHost(file));
        return text ? cxx::modules::HeaderUnitImport(*text) : std::nullopt;
    };
    // A program whose emulator, registered without the F flag, isn't in its
    // sandbox (SANDBOX-010 rule 5).
    if (!r.missing_emulators.empty()) {
        const auto& m = r.missing_emulators.front();
        const std::string what = std::format("{} runs through the emulator {}, which binfmt_misc registers without the F flag: the emulator "
                                             "isn't in the job's sandbox without caps.emulation (use caps.emulation in the rule)",
                                             m.program, m.emulator);
        res.error = failedStep.empty() ? std::format("{}: {}", who, what) : std::format("{}: the {} step: {}", who, failedStep, what);
        jobLine("failed", r.output);
        return res;
    }
    if (!r.violations.empty()) {
        const std::string what = sandbox::ViolationsText(r.violations);
        res.error = failedStep.empty() ? std::format("{}: {}", who, what) : std::format("{}: the {} step: {}", who, failedStep, what);
        // A scan job that read a header unit also names the import (CXX-006).
        if (auto import = headerUnit()) res.error = std::format("{}; {}", unsupported(*import), what);
        jobLine("failed", r.output);
        return res;
    }
    // Past its time limit: a job failure, which publishes nothing (SANDBOX-003).
    if (r.timed_out) {
        res.error = std::format("{}: timed out after {}", who, TimeLimitText(req.job ? req.job->resources.timeout : 3600));
        jobLine("failed", r.output);
        return res;
    }
    // Cancelled while it ran, by a second interrupt (ENGINE-003): its line
    // says so, and it publishes nothing (CACHE-INV-002).
    if (r.cancelled) {
        res.cancelled = true;
        res.error = std::format("{}: {}", who, r.error.value_or("cancelled"));
        jobLine("cancelled", "");
        return res;
    }
    if (r.error) {
        res.error = failedStep.empty() ? std::format("{}: {}", who, *r.error) : std::format("{}: the {} step: {}", who, failedStep, *r.error);
        jobLine("failed", r.output);
        return res;
    }
    // A check that couldn't be performed (DSL-044 rule 6).
    if (checked && !checked->error.empty()) {
        res.error = std::format("{}: the check couldn't be performed: {}", who, checked->error);
        jobLine("failed", r.output);
        return res;
    }
    // Every diagnostic clang-tidy reports fails a cxx.tidy job, whatever its
    // exit code, which is 0 for warnings (CXX-010 rule 6). A clean source
    // gets its empty output (rule 7).
    if (tidyJob) {
        const std::size_t n = cxx::TidyDiagnostics(r.output);
        const std::string source = job.fields.contains("source") ? job.fields.at("source").text : std::string();
        if (n > 0) {
            res.error = std::format("{}: clang-tidy reported {} diagnostic{} for {}", who, n, n == 1 ? "" : "s", source);
            jobLine("failed", r.output);
            return res;
        }
        if (r.exit_code != 0) {
            res.error = std::format("{}: clang-tidy exited with code {} checking {}", who, r.exit_code, source);
            jobLine("failed", r.output);
            return res;
        }
        for (const auto& o : job.outputs) writeText(slash(slash(stage, "out"), o), "");
    }
    if (!k8sError.empty()) {
        res.error = std::format("{}: {}", who, k8sError);
        jobLine("failed", r.output);
        return res;
    }
    if (r.exit_code != 0) {
        res.error = failedStep.empty() ? std::format("{}: the command exited with code {}", who, r.exit_code)
                                       : std::format("{}: the {} step exited with code {}", who, failedStep, r.exit_code);
        // A googletest program names the tests that failed in its report,
        // or ended without one (CXX-007, CXX-008).
        // go test names the packages and tests that failed (GO-002).
        if (goJob) {
            std::optional<std::string> written;
            if (!job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            res.error = std::format("{}: {}", who, golang::Failure(job, r.exit_code, written));
        }
        // cargo test names the packages and tests that failed (RUST-002).
        if (rustJob) {
            std::optional<std::string> written;
            if (!job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            res.error = std::format("{}: {}", who, rust::Failure(job, r.exit_code, written));
        }
        // zig's output, or for zig test the tests that failed (ZIG-001,
        // ZIG-002).
        if (zigJob) {
            std::optional<std::string> written;
            if (job.kind == "zig.test" && !job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) {
                written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            }
            res.error = std::format("{}: {}", who, zig::Failure(job, r.exit_code, written, r.output));
        }
        // csc's output, or the helper's error (DOTNET-003 rules 2 and 6).
        if (dotnet::IsPrimitive(job.kind)) res.error = std::format("{}: {}", who, dotnet::Failure(job, r.exit_code, r.output));
        // javac's output, or the tests that failed (JAVA-003, JAVA-004).
        if (javaJob) {
            std::optional<std::string> written;
            if (job.kind == "java.test" && !job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) {
                written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            }
            res.error = std::format("{}: {}", who, java::Failure(job, r.exit_code, written, r.output));
        }
        // npm's output, the helper's own error, or for npm.test the tests
        // that failed (NODE-001 to NODE-003).
        if (nodeJob) {
            std::optional<std::string> written;
            if (job.kind == "npm.test" && !job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) {
                written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            }
            res.error = std::format("{}: {}", who, node::Failure(job, r.exit_code, written, r.output));
        }
        // MkDocs's warnings and errors, or doxygen's warnings (DOCS-001
        // rule 4, DOCS-002 rule 5).
        if (docs::IsPrimitive(job.kind)) res.error = std::format("{}: {}", who, docs::Failure(job, r.exit_code, r.output));
        // protoc's messages name the .proto files by their workspace paths (PROTO-001).
        if (protobuf::IsPrimitive(job.kind)) res.error = std::format("{}: {}", who, protobuf::Failure(job.fields, r.exit_code, r.output));
        // flatc's messages name the schemas by their workspace paths (FLATBUF-001).
        if (flatbuffers::IsPrimitive(job.kind)) res.error = std::format("{}: {}", who, flatbuffers::Failure(job.fields, r.exit_code, r.output, root));
        // The test that failed and why, or the tests ctest or meson test
        // reported failed (CMAKE-003 rule 9, MESON-003 rule 9).
        if (testJob) res.error = std::format("{}: the test \"{}\" failed: {}", who, testSpec->test, testWhy);
        if (testAll) {
            std::vector<std::string> failed;
            if (!job.outputs.empty()) {
                if (auto x = readWhole(slash(slash(stage, "out"), job.outputs.front()))) failed = cmake::testrun::FailedTests(*x);
            }
            std::string names;
            for (const auto& n : failed) names += (names.empty() ? "" : ", ") + n;
            const std::string runner = job.kind == "cmake.test_all" ? "ctest" : "meson test";
            res.error = failed.empty() ? std::format("{}: {} exited with status {}", who, runner, r.exit_code)
                                       : std::format("{}: {} failed: {}", who, failed.size() == 1 ? "the test" : "the tests", names);
            if (failed_report_ && !job.outputs.empty()) {
                if (auto xml = readWhole(slash(slash(stage, "out"), job.outputs.front()))) failed_report_(req.name, *xml);
            }
        }
        if (testJob && failed_report_ && !job.outputs.empty()) {
            if (auto xml = readWhole(slash(slash(stage, "out"), job.outputs.front()))) failed_report_(req.name, *xml);
        }
        // pytest names the tests that failed in its report (PYTHON-002).
        if (python::RunsPytest(job.kind)) {
            std::optional<std::string> written;
            if (job.kind == "pytest.test" && !job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) {
                written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            }
            res.error = std::format("{}: {}", who, python::PytestFailure(job, r.exit_code, written, r.output));
        }
        if (cxx::googletest::IsPrimitive(job.kind)) {
            std::optional<std::string> written;
            if (!job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.front()))) written = readWhole(slash(slash(stage, "out"), job.outputs.front()));
            res.error = std::format("{}: {}", who, cxx::googletest::Failure(job, r.exit_code, written));
            // The coverage helper's own error, once the tests passed
            // (COVERAGE-001 rule 4).
            if (covJob) {
                if (auto e = readWhole(slash(slash(stage, "out"), cxx::googletest::CoverageErrorFile(job)))) res.error = std::format("{}: {}", who, *e);
            }
        }
        // The files that failed, from its report, named once with the task
        // instance (LINT-001 rule 5); the report, for the email report
        // (ENGINE-015 rule 9).
        if (lintJob) {
            std::optional<std::string> written;
            if (!job.outputs.empty() && isRegular(slash(slash(stage, "out"), job.outputs.back()))) written = readWhole(slash(slash(stage, "out"), job.outputs.back()));
            const std::string marker = " lint.run ";
            const std::size_t at = req.name.find(marker);
            const std::string instance = at == std::string::npos ? req.name : req.name.substr(0, at);
            res.error = lint::Failure(instance, job, r.exit_code, written, r.output);
            if (failed_report_ && written) failed_report_(req.name, *written);
        }
        // The JUnit report a failed test job wrote, for the email report
        // (ENGINE-015 rule 9).
        if (failed_report_ && (goJob || rustJob || python::RunsPytest(job.kind) || job.kind == "java.test" || cxx::googletest::IsPrimitive(job.kind)) && !job.outputs.empty() &&
            job.outputs.front().ends_with(".xml")) {
            if (auto xml = readWhole(slash(slash(stage, "out"), job.outputs.front()))) failed_report_(req.name, *xml);
        }
        if (auto import = headerUnit()) res.error = unsupported(*import);
        jobLine("failed", r.output);
        return res;
    }
    // A test script that exited with 0 without its JUnit report (NODE-003
    // rule 3).
    if (job.kind == "npm.test" && !job.outputs.empty() && !isRegular(slash(slash(stage, "out"), job.outputs.front()))) {
        res.error = std::format("{}: {}", who, node::MissingReport(job));
        jobLine("failed", r.output);
        return res;
    }
    if (scan && !job.outputs.empty()) {
        auto text = readWhole(slash(slash(stage, "out"), job.outputs.front()));
        auto parsed = text ? cxx::modules::ParseP1689(*text) : std::variant<cxx::modules::ScanResult, std::string>(std::string("it is missing"));
        if (auto* e = std::get_if<std::string>(&parsed)) {
            res.error = std::format("{}: its scan result {} can't be read: {}", who, job.outputs.front(), *e);
            jobLine("failed", r.output);
            return res;
        }
        if (auto import = cxx::modules::UnsupportedImport(std::get<cxx::modules::ScanResult>(parsed))) {
            res.error = unsupported(*import);
            jobLine("failed", r.output);
            return res;
        }
    }
    // rule.meson's install: install/include exists even if the project
    // installs no headers, and with shared, each library of libs is also at
    // the top of ${out}, beside the executables that link it (MESON-001).
    // rule.autotools's build job too (AUTOTOOLS-001 rules 7 and 9), with
    // the file the DT_SONAME of install/lib/lib<name>.so names, if that
    // differs, which it stores beside them and adds to the shared
    // artifact's files with the list autotools::AddedFile (AUTOTOOLS-001
    // rule 9, S20).
    std::vector<std::string> sonameOutputs;
    std::vector<std::pair<std::string, std::string>> sonameAdded;
    if (job.kind == "meson" || job.kind == "meson.install" || job.kind == "autotools.build") {
        os::MkdirAll(slash(slash(slash(stage, "out"), "install"), "include"), 0777);
        auto shared = job.fields.find("shared");
        auto libs = job.fields.find("libs");
        if (shared != job.fields.end() && shared->second.b && libs != job.fields.end()) {
            std::string ext = req.config->attrs.at("os").Plain() == "macos" ? ".dylib" : ".so";
            for (const auto& l : libs->second.items) {
                std::string file = "lib" + l.Plain() + ext;
                const std::string lib = slash(slash(slash(slash(stage, "out"), "install"), "lib"), file);
                if (exists(lib)) copyFile(lib, slash(slash(stage, "out"), file), true);
                if (job.kind != "autotools.build" || !exists(lib)) continue;
                auto soname = ident::Soname(lib);
                if (!soname || *soname == file || soname->find_first_of("/\t\n") != std::string::npos || *soname == "." || *soname == ".." ||
                    *soname == autotools::AddedFile) {
                    continue;
                }
                const std::string named = slash(slash(slash(slash(stage, "out"), "install"), "lib"), *soname);
                if (!exists(named)) continue;
                copyFile(named, slash(slash(stage, "out"), *soname), true);
                sonameOutputs.push_back(*soname);
                sonameAdded.emplace_back(file, *soname);
            }
        }
        if (!sonameAdded.empty()) {
            writeText(slash(slash(stage, "out"), autotools::AddedFile), autotools::EncodeAdded(sonameAdded));
            sonameOutputs.push_back(autotools::AddedFile);
        }
    }
    // With pkgconfig, the task's libraries from its installed modules,
    // after the install step (CMAKE-001, MESON-001): searched in its own
    // install tree, then where its pkg-config searches, its dependencies'
    // install trees and the modules of its system libraries
    // (PKGCONFIG-001, PKGCONFIG-002).
    if (resolvesLibraries) {
        std::vector<pkgconfig::SearchDir> dirs;
        std::vector<std::string> installs;
        // A path of the job's files where it is on this machine.
        auto hostOf = [&](const dsl::Segment& s) {
            std::string at;
            if (const std::string* it = req.staged.Find(StagedKey(s.producer, s.text))) at = slash(slash(stage, "deps"), *it);
            else at = s.producer.empty() ? slash(root, s.text) : slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(s.producer))), s.text);
            return normal(onHost(at));
        };
        for (const auto& [name, lines] : job.files) {
            if (name != pkgconfig::PathFile) continue;
            for (const auto& l : lines) {
                std::string dir;
                for (const auto& s : l.segments) {
                    if (s.kind != dsl::Segment::Kind::path) {
                        dir += s.text;
                        continue;
                    }
                    std::string install = hostOf(s);
                    if (std::find(installs.begin(), installs.end(), install) == installs.end()) installs.push_back(install);
                    dir += install;
                }
                dirs.push_back(pkgconfig::SearchDir{normal(dir), true});
            }
        }
        const std::string syslibDir = slash(slash(stage, "pkgconfig-libraries"), "syslib");
        os::MkdirAll(syslibDir, 0777);
        for (const auto& m : modules) writeText(slash(syslibDir, m->resolved.module + ".pc"), pkgconfig::Flattened(m->resolved));
        dirs.push_back(pkgconfig::SearchDir{syslibDir, false});
        std::vector<std::string> wanted;
        for (const auto& m : job.fields.at("pkgconfig").items) wanted.push_back(m.Plain());
        const std::string out = slash(stage, "out");
        auto resolved = pkgconfig::TaskLibraries(wanted, out, dirs, installs, ".a");
        if (auto* e = std::get_if<std::string>(&resolved)) {
            res.error = std::format("{}: {}", req.name, *e);
            jobLine("failed", r.output);
            return res;
        }
        writeText(slash(out, pkgconfig::LibsFile), pkgconfig::EncodeLibraries(std::get<pkgconfig::Libraries>(resolved)));
    }
    // A meson.configure job leaves out of its artifact the links meson setup
    // wrote that name, through each other, what an edge outputs, as a shared
    // library's versioned names, and records them for its import job; the
    // job of that edge makes them after its command (MESON-002 rule 17).
    if (job.kind == "meson.configure") {
        namespace native = cmake::native;
        const std::string build = slash(slash(stage, "out"), "build");
        std::vector<std::string> entries;
        (void)treeEntries(build, build, true, entries);
        std::vector<meson::Link> links;
        for (const auto& rel : entries) {
            auto t = typeOf(slash(build, rel));
            if (!t || !(*t & os::ModeSymlink)) continue;
            auto [target, lerr] = filepath::Readlink(slash(build, rel));
            if (!lerr) links.emplace_back(rel, target.str());
        }
        auto graph = links.empty() ? std::variant<cmake::ninja::Graph, std::string>(std::string())
                                   : cmake::ninja::Parse("build.ninja", [&](const std::string& rel) -> std::optional<std::string> {
                                         if (!filepath::IsAbs(rel)) return readWhole(slash(build, rel));
                                         std::string p = normal(rel);
                                         if (!p.starts_with(std::string(native::BuildDir) + "/")) return std::nullopt;
                                         return readWhole(slash(build, p.substr(std::string(native::BuildDir).size() + 1)));
                                     });
        // A graph that can't be parsed fails the import job (MESON-002).
        if (auto* g = std::get_if<cmake::ninja::Graph>(&graph)) {
            auto written = [&](const std::string& rel) {
                auto t = typeOf(slash(build, rel));
                return t && !(*t & os::ModeSymlink);
            };
            auto left = meson::SetupLinks(links, written, *g, native::BuildDir);
            for (const auto& [path, target] : left) (void)os::Remove(slash(build, path));
            if (!left.empty()) writeText(slash(build, meson::LinksFile), meson::EncodeLinks(left));
        }
    }
    // An edge job's links, after its command (MESON-002 rule 17).
    if (auto it = job.fields.find("links"); edge && it != job.fields.end()) {
        const auto& items = it->second.items;
        for (std::size_t k = 0; k + 1 < items.size(); k += 2) {
            const std::string to = slash(slash(slash(stage, "out"), "build"), items[k].Plain());
            os::MkdirAll(parentPath(to), 0777);
            if (auto lec = cache::PlaceLink(items[k + 1].Plain(), to)) {
                res.error = std::format("{}: can't make the symbolic link \"{}\": {}", req.name, items[k].Plain(), lec.message());
                jobLine("failed", r.output);
                return res;
            }
        }
    }
    // A python.wheels job: its interpreter reported its tags and markers'
    // environment; Jolt fetches the wheels from the job's index, outside the
    // sandbox (PYTHON-001 rules 4 to 6).
    if (job.kind == "python.wheels") {
        auto fileText = [&](const char* name) {
            std::string text;
            for (const auto& [n, lines] : job.files) {
                if (n != name) continue;
                for (const auto& l : lines) text += l.Plain() + "\n";
            }
            return text;
        };
        auto lockField = job.fields.find("packages");
        const std::string lock = lockField == job.fields.end() ? std::string("the packages file") : lockField->second.Plain();
        std::string index = fileText(python::IndexFileName);
        while (!index.empty() && index.back() == '\n') index.pop_back();
        auto fail = [&](const std::string& why) {
            res.error = std::format("{}: {}", req.name, why);
            jobLine("failed", r.output);
            return res;
        };
        if (auto e = python::CheckIndex(index)) return fail(*e);
        auto probeText = readWhole(slash(slash(stage, "tmp"), python::ProbeOutput));
        if (!probeText) return fail("the interpreter reported no tags");
        auto probe = python::ParseProbe(*probeText);
        if (auto* e = std::get_if<std::string>(&probe)) return fail(*e);
        auto reqs = python::ParseRequirements(fileText(python::RequirementsFile));
        if (auto* e = std::get_if<python::RequirementError>(&reqs)) return fail(std::format("{}:{}: {}", lock, e->line, e->message));
        TransferStop stop(req.cancel);
        TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
        download::Options o = http_;
        o.progress = transfer.Progress();
        o.ctx = stop.Ctx();
        o.credentials = credentials();  // DOWNLOAD-003 rule 2
        const std::string wheels = slash(slash(stage, "out"), "wheels");
        os::MkdirAll(wheels, 0777);
        auto e = python::FetchWheels(std::get<std::vector<python::Requirement>>(reqs), std::get<python::Probe>(probe), index, lock, wheels, slash(stage, "tmp"), o);
        if (e) e = o.credentials->Redact(*e);
        transfer.End();
        if (e) {
            if (stop.Stopped()) {
                res.cancelled = true;
                res.error = std::format("{}: cancelled", req.name);
                jobLine("cancelled", "");
                return res;
            }
            return fail(*e);
        }
    }
    // A perl.lib job: the interpreter wrote the first error it found, which
    // is the job's, or installed the modules (PERL-001 rule 7).
    if (job.kind == "perl.lib") {
        if (auto text = readWhole(slash(slash(stage, "tmp"), perl::LibErrorFile)); text && !text->empty()) {
            res.error = std::format("{}: {}", req.name, *text);
            jobLine("failed", r.output);
            return res;
        }
    }
    // A python.venv job: its interpreter laid out the environment; Jolt
    // installs the wheels into it as pip does, without running their code
    // (PYTHON-001 rule 7), for the fixed path where jobs read it.
    if (job.kind == "python.venv") {
        auto fail = [&](const std::string& why) {
            res.error = std::format("{}: {}", req.name, why);
            jobLine("failed", r.output);
            return res;
        };
        auto layoutText = readWhole(slash(slash(stage, "tmp"), python::LayoutOutput));
        if (!layoutText) return fail("the interpreter wrote no layout of the environment");
        auto layout = python::ParseLayout(*layoutText);
        if (auto* e = std::get_if<std::string>(&layout)) return fail(*e);
        std::string wheels;
        for (const auto& in : job.inputs) {
            if (!in.producer.empty() && in.text.starts_with("wheels")) wheels = slash(cache_.FilesDir(ident::Hex(req.producers.at(in.producer))), "wheels");
        }
        auto prefixField = job.fields.find("prefix");
        if (wheels.empty() || prefixField == job.fields.end()) return fail("the job has no wheels or prefix");
        const std::string prefix = inJob(slash(slash(stage, "deps"), prefixField->second.Plain()));
        if (auto e = python::InstallWheels(wheels, slash(slash(stage, "out"), "venv"), std::get<python::Layout>(layout), prefix)) return fail(*e);
    }
    // The files it stores: its output files, and every file below its
    // output directories (DSL-008). A symbolic link among them is stored as
    // a link, never followed (CACHE-004). An empty directory below the
    // output directory is kept: a declared output directory that is empty,
    // or one below it; never ${out} itself (CACHE-005).
    // The opaque ninja job's outputs are the files its run wrote below the
    // build directory, not the source files shown there (NINJA-001 rule
    // 13): their mount points, and the directories left empty, go.
    if (job.kind == "ninja") {
        const std::string build = slash(slash(stage, "out"), "build");
        std::set<std::string> dirs;
        for (const auto& rel : ninjaShown) {
            (void)os::Remove(slash(build, rel));
            for (std::string d = parentPath(rel); !d.empty() && d != "." && d != "/"; d = parentPath(d)) dirs.insert(d);
        }
        for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
            if (cache::IsEmptyDirectory(slash(build, *it))) (void)os::Remove(slash(build, *it));
        }
    }
    std::vector<std::string> files;
    const std::string out = slash(stage, "out");
    for (const auto& o : job.outputs) {
        if (o.ends_with("/")) {
            if (!isDirectory(slash(out, o))) {
                res.error = std::format("{}: the declared output directory \"{}\" is missing", req.name, o);
                jobLine("failed", r.output);
                return res;
            }
            const std::string top = slash(out, o);
            if (cache::IsEmptyDirectory(top)) {
                std::string rel = relativeTo(normal(top), out);
                while (rel.ends_with("/")) rel.pop_back();
                if (!rel.empty() && rel != ".") files.push_back(rel);
                continue;
            }
            treeEntries(normal(top), out, true, files);
            continue;
        }
        files.push_back(o);
        if (!fileOrLink(slash(out, o))) {
            res.error = std::format("{}: the declared output \"{}\" is missing", req.name, o);
            jobLine("failed", r.output);
            return res;
        }
    }
    for (const auto& f : sonameOutputs) files.push_back(f);
    // An output inside an output directory is stored once.
    {
        std::set<std::string> seen;
        std::erase_if(files, [&](const std::string& f) { return !seen.insert(f).second; });
    }
    std::optional<cache::LocalCache::IncludeRecord> added;  // for the shared cache, once stored
    if (depfileEdge) {
        // The candidate headers its depfile lists give its fingerprint and a
        // new include record (CMAKE-002, IDENT-002): files of the source
        // directory and of the configure job's artifact, by their keys.
        namespace native = cmake::native;
        const std::string src = native::SourceDir, bld = ninjaJob ? ninjaBuild : std::string(native::BuildDir);
        cache::LocalCache::IncludeRecord record;
        // Its depfile's, or with deps = msvc, its output's (NINJA-001 rule 9).
        for (const auto& dep : msvcDepsEdge ? shownIncludes : DependencyFile(slash(slash(out, "build"), depfile))) {
            std::string p = normal(dep.starts_with("/") ? dep : slash(bld, dep));
            std::string key;
            if (ninjaJob) {
                // Every file it read where jobs may read (NINJA-001 rule 9):
                // below the build directory, of a dependency's artifact, or
                // beside the build directory, where a ../ path names it.
                if (p.starts_with(bld + "/")) {
                    key = sourceKey(*srcdir, p.substr(bld.size() + 1));
                } else if (auto v = stagedValue(req, p)) {
                    key = v->producer.empty() ? v->text : v->producer + ":" + v->text;
                } else if (p.starts_with(std::string(ninja::JobRoot) + "/")) {
                    // Where the workspace or artifact that holds the build
                    // directory is mirrored.
                    const std::string text = p.substr(std::strlen(ninja::JobRoot) + 1);
                    key = srcdir->producer.empty() ? text : srcdir->producer + ":" + text;
                } else if (const std::string ws = normal(root); p.starts_with(ws + "/")) {
                    // A workspace file at its own path, where an absolute
                    // path names it (rule 6).
                    key = p.substr(ws.size() + 1);
                } else {
                    continue;
                }
            } else if (p.starts_with(src + "/")) {
                key = sourceKey(*srcdir, p.substr(src.size() + 1));
            } else if (p.starts_with(bld + "/")) {
                key = configured->producer + ":" + configured->text + p.substr(bld.size() + 1);
            } else {
                continue;
            }
            auto hash = contentNow(key);
            if (!hash) continue;
            ident::ReadHeader h{key, *hash};
            if (std::find(record.begin(), record.end(), h) == record.end()) record.push_back(h);
        }
        std::sort(record.begin(), record.end(), [](const ident::ReadHeader& a, const ident::ReadHeader& b) { return a.path < b.path; });
        cache_.AddIncludeRecord(ident::Hex(base), record);
        added = record;
        res.fingerprint = ident::CompileFingerprint(base, record);
        fp = ident::Hex(res.fingerprint);
        keepFingerprint(base, record, res.fingerprint);
    } else if (compile) {
        // The candidate headers it read, as its compiler reports them, give
        // its fingerprint and a new include record (IDENT-002).
        // Where the job sees a file of its own or of another job's
        // artifact.
        auto realPath = [&](const dsl::Value& v) {
            std::string real;
            if (const std::string* it = req.staged.Find(StagedKey(v.producer, v.text))) {
                real = slash(slash(stage, "deps"), *it);
            } else if (v.producer.empty()) {
                real = slash(root, v.text);
            } else {
                real = slash(slash(slash(stage, "deps"), ident::Hex(req.producers.at(v.producer))), v.text);
            }
            return normal(real);
        };
        std::map<std::string, const Candidate*> byPath;
        for (const auto& c : candidates) {
            byPath[realPath(*c.value)] = &c;
            // A workspace header staged by name is also at its workspace
            // path, where the compiler finds it beside a source that
            // includes it with quotes.
            if (c.value->producer.empty()) byPath.emplace(normal(slash(root, c.value->text)), &c);
        }
        std::vector<std::string> deps;
        if (depfileJob) {
            // A plain job's depfile names the candidates it read, and may
            // name its declared inputs, which count by content already;
            // anything else fails the job (IDENT-002).
            std::string depfile = slash(out, job.depfile);
            auto text = isRegular(depfile) ? readWhole(depfile) : std::nullopt;
            if (!text) {
                res.error = std::format("{}: its depfile \"{}\" is missing after the command succeeded", req.name, job.depfile);
                jobLine("failed", r.output);
                return res;
            }
            auto parsed = ParseDependencyFile(*text);
            if (auto* e = std::get_if<std::string>(&parsed)) {
                res.error = std::format("{}: its depfile \"{}\" can't be parsed: {}", req.name, job.depfile, *e);
                jobLine("failed", r.output);
                return res;
            }
            deps = std::get<std::vector<std::string>>(std::move(parsed));
            std::vector<std::string> inputs;  // where its declared inputs are, files or directories
            for (const auto& in : job.inputs) inputs.push_back(realPath(in));
            for (const auto& in : job.inputs) {
                if (in.producer.empty()) inputs.push_back(normal(slash(root, in.text)));
            }
            for (const auto& dep : deps) {
                std::string p = dep;
                if (!filepath::IsAbs(p)) p = slash(spec.cwd, p);
                std::string at = normal(fromJob(normal(p)));
                if (byPath.contains(at)) continue;
                bool input = std::any_of(inputs.begin(), inputs.end(), [&](std::string dir) {
                    if (at == dir) return true;
                    if (!dir.ends_with("/")) dir += "/";
                    return at.starts_with(dir);
                });
                if (input) continue;
                res.error = std::format("{}: its depfile \"{}\" names \"{}\", which is neither a candidate nor an input of the job", req.name,
                                        job.depfile, dep);
                jobLine("failed", r.output);
                return res;
            }
        } else if (msvcCompile) {
            deps = std::move(shownIncludes);
        } else {
            deps = DependencyFile(slash(slash(stage, "tmp"), "deps.d"));
        }
        cache::LocalCache::IncludeRecord record;
        for (const auto& dep : deps) {
            std::string p = dep;
            if (!filepath::IsAbs(p)) p = slash(spec.cwd, p);
            auto it = byPath.find(normal(fromJob(normal(p))));
            if (it == byPath.end()) continue;
            ident::ReadHeader h{it->second->key, it->second->hash};
            if (std::find(record.begin(), record.end(), h) == record.end()) record.push_back(h);
        }
        std::sort(record.begin(), record.end(), [](const ident::ReadHeader& a, const ident::ReadHeader& b) { return a.path < b.path; });
        cache_.AddIncludeRecord(ident::Hex(base), record);
        added = record;
        res.fingerprint = ident::CompileFingerprint(base, record);
        fp = ident::Hex(res.fingerprint);
        keepFingerprint(base, record, res.fingerprint);
    }
    // After a failure, its outputs go only into session artifacts, which
    // session_out took: nothing is stored (ENGINE-018 rule 5,
    // CACHE-INV-002).
    if (req.after_failure) {
        jobLine("succeeded", r.output);
        return res;
    }
    if (auto e = cache_.Store(fp, out, files, stored)) {
        // Such as a symbolic link that breaks CACHE-004's target rule: the
        // job fails, and publishes nothing.
        res.error = std::format("{}: {}", req.name, *e);
        jobLine("failed", r.output);
        return res;
    }
    if (added && shared_.added && req.taint.empty()) shared_.added(req.name, base, *added);
    jobLine("succeeded", r.output);
    return res;
}

std::vector<std::string> AddedWith(cache::LocalCache& cache, const std::string& fp, const std::string& path) {
    if (path.empty() || path.ends_with("/") || path == autotools::AddedFile) return {};
    auto a = cache.Read(fp, false);
    auto* art = std::get_if<cache::Artifact>(&a);
    if (!art || std::none_of(art->files.begin(), art->files.end(), [](const cache::FileEntry& f) { return f.path == autotools::AddedFile && f.IsFile(); })) {
        return {};
    }
    // Checked as any file of the artifact is before it is read (CACHE-001);
    // a corrupt artifact is removed, and placing its files reports it.
    if (cache.Check(fp, autotools::AddedFile)) return {};
    auto text = readWhole(slash(cache.FilesDir(fp), autotools::AddedFile));
    return text ? autotools::AddedWith(*text, path) : std::vector<std::string>{};
}

}  // namespace jolt::engine
