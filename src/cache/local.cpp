#include "cache/local.hpp"
#include "files/paths.hpp"

#include "cache/links.hpp"

#include "files/acl.hpp"
#include "files/sys.hpp"
#include "util/files.hpp"
#include "util/text.hpp"
#if defined(__linux__)
#include "sandbox/sandbox.hpp"
#endif

#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <system_error>

namespace jolt::cache {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// The message of an error, as std::error_code's message gave it for a
// system call's error (strerror's).
std::string message(const gopp::error& err) {
    if (!err) return {};
#if !defined(_WIN32)
    if (const auto* e = errors::As<syscall::Errno>(err)) return std::generic_category().message(e->Code);
#endif
    // On Windows an Errno is a Windows error, which go++ names: strerror
    // would take ERROR_SHARING_VIOLATION (32) for EPIPE, "Broken pipe".
    return std::string(err->Error().view());
}

std::string join(std::string_view a, std::string_view b) { return filepath::Join(a, b).str(); }

}  // namespace

std::string DefaultDirectory() {
#if defined(__APPLE__)
    auto [home, ok] = os::LookupEnv("HOME");
    return join(ok ? home.view() : ".", "Library/Caches/jolt");
#elif defined(_WIN32)
    auto [local, ok] = os::LookupEnv("LOCALAPPDATA");
    return join(ok ? local.view() : ".", "jolt");
#else
    if (auto x = os::Getenv("XDG_CACHE_HOME"); !x.empty()) return join(x, "jolt");
    auto [home, ok] = os::LookupEnv("HOME");
    return join(ok ? home.view() : ".", ".cache/jolt");
#endif
}

std::uint64_t LimitFor(std::uint64_t total) { return std::min(total / 10, std::uint64_t(100) << 30); }

bool IsEmptyDirectory(const std::string& p) {
    auto [fi, err] = os::Lstat(p);
    if (err || !fi->IsDir()) return false;
    auto [d, oerr] = os::Open(p);
    if (oerr) return false;
    auto [entries, rerr] = d->ReadDir(1);
    (void)d->Close();
    return entries.empty() && rerr == io::EOF_;
}

namespace {

// Free bytes on the file system that holds p.
std::optional<std::uint64_t> freeBytes(const std::string& p) {
    auto s = files::SpaceOf(p);
    if (!s) return std::nullopt;
    return s->avail;
}

}  // namespace

std::uint64_t DefaultLimit(const std::string& dir) {
    // The nearest directory of dir's that exists, up to its first element.
    std::string p = dir;
    while (os::Stat(p).second) {
        std::string parent = filepath::Dir(p).str();
        if (p.find('/') == std::string::npos || parent == p) break;
        p = std::move(parent);
    }
    auto s = files::SpaceOf(p);
    if (!s) return std::uint64_t(100) << 30;
    return LimitFor(s->total);
}

namespace {

constexpr const char* manifestName = "manifest";
constexpr const char* outputName = "output";
constexpr const char* usedName = "used";

bool processAlive(long pid) { return files::ProcessAlive(pid); }

// Copies the file from to to, replacing it, with from's permissions, as
// std::filesystem::copy_file with overwrite_existing did, less those of
// drop and with those of add.
gopp::error copyFile(const std::string& from, const std::string& to, os::FileMode drop = 0, os::FileMode add = 0) {
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = in->Stat();
    if (serr) return serr;
    if (!fi->Mode().IsRegular()) return fi->IsDir() ? syscall::EISDIR_ : syscall::ENOTSUP_;
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0200);
    if (oerr) return oerr;
    if (auto e = out->Chmod(((fi->Mode() & (os::ModePerm | os::ModeSetuid | os::ModeSetgid | os::ModeSticky)) & ~drop) | add)) return e;
    auto [n, cerr] = io::Copy(*out, *in);
    (void)n;
    auto clerr = out->Close();
    return cerr ? cerr : clerr;
}

bool validFingerprint(const std::string& fp) {
    return fp.size() == 64 && fp.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// What a file's record holds (CACHE-001): its inode number, size,
// modification time and change time, in nanoseconds, when its content last
// matched its hash. Any write changes the times; replacing it, the inode.
using Stamp = FileStamp;

// One lstat (ADR-0020), into a Stat_t on the stack: syscall::Lstat rather
// than os::Lstat, which would allocate a FileInfo per file of the check.
std::optional<Stamp> stampOf(const std::string& p) {
    files::Stat_t st;
    if (files::Lstat(p, &st) || (st.Mode & syscall::S_IFMT_) != syscall::S_IFREG_) return std::nullopt;
    Stamp s;
    s.ino = st.Ino;
    s.size = static_cast<std::uint64_t>(st.Size);
    s.mtime = files::ModTimeNs(st);
    s.ctime = files::ChangeTimeNs(st);
    return s;
}

// A file whose times are this close to now may still be written within the
// same tick of the file system's clock without its times changing, so its
// record isn't kept and it is hashed again next time (as git's racy index).
// Files the cache stores itself are exempt: nothing else writes them then.
constexpr std::int64_t racyNs = 100'000'000;

bool racy(const Stamp& s) { return time::Now().UnixNano() - std::max(s.mtime, s.ctime) < racyNs; }

constexpr const char* checkedName = "checked";

// The records of an artifact's files: "<ino> <size> <mtime> <ctime> <path>".
std::map<std::string, Stamp> readStamps(const std::string& file) {
    std::map<std::string, Stamp> out;
    std::istringstream in(util::ReadFile(file).value_or(""));
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        Stamp s;
        std::string path;
        if (!(ls >> s.ino >> s.size >> s.mtime >> s.ctime)) continue;
        ls.get();
        std::getline(ls, path);
        if (!path.empty()) out[path] = s;
    }
    return out;
}

// Written whole and renamed into place, so that a reader never sees half a
// record; of two writers at once, one's records are kept, and both are true.
// The change of the file's size: what it adds to the cache's (CACHE-001).
std::int64_t writeStamps(const std::string& file, const std::map<std::string, Stamp>& stamps) {
    std::string text;
    for (const auto& [path, s] : stamps) text += std::format("{} {} {} {} {}\n", s.ino, s.size, s.mtime, s.ctime, path);
    std::string tmp = file + "." + std::to_string(os::Getpid()) + "." + util::RandomSuffix();
    if (os::WriteFile(tmp, text, 0666)) {
        (void)os::Remove(tmp);
        return 0;
    }
    std::int64_t was = 0;
    if (files::Stat_t st; !files::Lstat(file, &st)) was = st.Size;
    if (os::Rename(tmp, file)) {
        (void)os::Remove(tmp);
        return 0;
    }
    return static_cast<std::int64_t>(text.size()) - was;
}

constexpr const char* sizeName = "size";
constexpr std::size_t sizeRecordLength = 42;

// The cache's counted size (CACHE-001 rule 8), and when a walk of the cache
// last set it, in nanoseconds since the epoch: "<bytes> <walked>\n", each
// number right-aligned in 20 characters, so that the record is always the
// same length and written at once.
struct SizeRecord {
    std::uint64_t bytes = 0;
    std::int64_t walked = 0;
};

template <typename T>
bool parseNumber(std::string_view f, T& v) {
    while (!f.empty() && f.front() == ' ') f.remove_prefix(1);
    auto [end, ec] = std::from_chars(f.data(), f.data() + f.size(), v);
    return !f.empty() && ec == std::errc{} && end == f.data() + f.size();
}

std::optional<SizeRecord> parseSize(std::string_view s) {
    if (s.size() != sizeRecordLength || s.back() != '\n' || s[20] != ' ') return std::nullopt;
    SizeRecord r;
    if (!parseNumber(s.substr(0, 20), r.bytes) || !parseNumber(s.substr(21, 20), r.walked)) return std::nullopt;
    return r;
}

}  // namespace

// The counted size, held: this process's sizeMu_, then an exclusive lock
// on size.lock, which the system releases if the process dies. Both files
// are opened each time, so that every process uses those at their paths,
// also after the cache's directory was removed and made again. Without
// them (a cache that can't be written), nothing is counted, and every store
// walks the cache.
class LocalCache::SizeLock {
public:
    explicit SizeLock(LocalCache& c) : mu_(c.sizeMu_) {
        if (auto [f, err] = os::OpenFile(join(c.dir_, "size.lock"), os::O_RDWR_ | os::O_CREATE_, 0600); !err) lock_ = f;
        if (auto [f, err] = os::OpenFile(join(c.dir_, sizeName), os::O_RDWR_ | os::O_CREATE_, 0600); !err) file_ = f;
        // Flock without LOCK_NB_ waits as a blocking call, which hands the
        // P to another thread meanwhile. Closing the file releases it.
        locked_ = lock_ && file_ && !files::Flock(*lock_, files::LOCK_EX);
    }
    ~SizeLock() {
        if (file_) (void)file_->Close();
        if (lock_) (void)lock_->Close();
    }
    SizeLock(const SizeLock&) = delete;
    SizeLock& operator=(const SizeLock&) = delete;

    // The counted size, if one is.
    std::optional<SizeRecord> Read() {
        if (!locked_) return std::nullopt;
        gopp::byte buf[64];
        auto [n, err] = file_->ReadAt(buf, 0);
        if (n <= 0) return std::nullopt;
        return parseSize(std::string_view(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n)));
    }
    void Write(SizeRecord r) {
        if (!locked_) return;
        std::string text = std::format("{:>20} {:>20}\n", r.bytes, r.walked);
        (void)file_->WriteAt(as_bytes(text), 0);
    }
    // Adds delta to the counted size, if one is counted; else the next
    // walk counts it.
    void Add(std::int64_t delta) {
        if (delta == 0) return;
        auto r = Read();
        if (!r) return;
        if (delta < 0) r->bytes -= std::min(r->bytes, static_cast<std::uint64_t>(-delta));
        else r->bytes += static_cast<std::uint64_t>(delta);
        Write(*r);
    }

private:
    std::lock_guard<sync::Mutex> mu_;
    ptr<os::File> lock_, file_;
    bool locked_ = false;
};

void LocalCache::adjustSize(std::int64_t delta) {
    if (delta == 0) return;
    SizeLock lock(*this);
    lock.Add(delta);
}

void LocalCache::makeRoom(std::uint64_t incoming) {
    SizeLock lock(*this);
    const std::int64_t now = time::Now().UnixNano();
    const std::int64_t interval = std::chrono::duration_cast<std::chrono::nanoseconds>(SizeWalkInterval).count();
    if (auto r = lock.Read(); r && now >= r->walked && now - r->walked < interval && r->bytes + incoming <= limit_) return;
    // Exactly what the cache holds, as eviction sees it.
    std::uint64_t size = Size();
    if (size + incoming > limit_) size -= std::min(size, evict(size + incoming - limit_));
    lock.Write(SizeRecord{size, now});
}

namespace {

}  // namespace

std::variant<std::unique_ptr<LocalCache>, std::string> LocalCache::Open(const std::string& dir, std::optional<std::uint64_t> limit) {
    if (auto err = os::MkdirAll(join(dir, "artifacts"), 0777)) return std::format("{}: can't create the local cache: {}", dir, message(err));
    (void)os::MkdirAll(join(dir, "tmp"), 0777);
    (void)os::MkdirAll(join(dir, "holds"), 0777);
    // Readable and writable only by its owner (CACHE-001).
    if (auto err = os::Chmod(dir, 0700)) return std::format("{}: can't restrict the local cache to its owner: {}", dir, message(err));
    // On Windows, an ACL of its owner, SYSTEM and the Administrators group
    // alone, inherited by all it holds (CACHE-001 rule 3).
    if (auto e = files::RestrictToOwner(dir)) return *e;

    // Partial data of processes that died while storing (tmp/<pid>-<random>).
    const std::string tmp = join(dir, "tmp");
    auto [entries, rerr] = os::ReadDir(tmp);
    for (const auto& e : entries) {
        std::string name = e->Name().str();
        long pid = std::strtol(name.c_str(), nullptr, 10);
        if (!processAlive(pid)) (void)os::RemoveAll(join(tmp, name));
    }
    auto cache = std::unique_ptr<LocalCache>(new LocalCache(dir, limit ? *limit : DefaultLimit(dir)));
    // Staging directories that no process holds: left by processes that
    // were killed, or that never held them (CACHE-001).
    cache->reclaimed_ = cache->ReclaimStages();
    return cache;
}

std::string LocalCache::artifactDir(const std::string& fp) const { return filepath::Join(dir_, "artifacts", fp.substr(0, 2), fp).str(); }

namespace {

}  // namespace

namespace {

// Marks a directory of the cache as used now: the modification time of its
// file used, created if it isn't there yet (CACHE-001 rule 9).
void markUsed(const std::string& dir) {
    const std::string used = join(dir, usedName);
    if (!os::Chtimes(used, time::Time{}, time::Now())) return;
    (void)os::WriteFile(used, "", 0666);
    (void)os::Chtimes(used, time::Time{}, time::Now());
}

}  // namespace

void LocalCache::touch(const std::string& fp) { markUsed(artifactDir(fp)); }

bool LocalCache::Has(const std::string& fp) {
    if (!validFingerprint(fp)) return false;
    if (!util::IsRegularFile(join(artifactDir(fp), manifestName))) return false;
    touch(fp);
    return true;
}

bool LocalCache::Contains(const std::string& fp) const { return validFingerprint(fp) && util::IsRegularFile(join(artifactDir(fp), manifestName)); }

std::optional<std::string> LocalCache::Store(const std::string& fp, const std::string& src, const std::vector<std::string>& files,
                                             const std::string& output, const std::map<std::string, std::string>& links) {
    if (!validFingerprint(fp)) return std::format("not a fingerprint: {}", fp);
    if (util::IsRegularFile(join(artifactDir(fp), manifestName))) {
        touch(fp);
        return std::nullopt;  // already there; never replaced (CACHE-INV-003)
    }

    // The files, symbolic links, each link by its target, never followed
    // (CACHE-004), and empty directories, by their path (CACHE-005); a link
    // and an empty directory count zero bytes.
    std::uint64_t bytes = output.size();
    std::vector<FileEntry> entries;
    for (const auto& f : files) {
        if (f.find('\n') != std::string::npos) return std::format("{}: an output's name can't contain a line break", f);
        FileEntry e;
        e.path = f;
        const std::string at = join(src, f);
        auto [st, lerr] = os::Lstat(at);
        if (auto l = links.find(f); l != links.end()) {
            e.link_target = l->second;
        } else if (!lerr && (st->Mode() & os::ModeSymlink)) {
            auto [target, rerr] = filepath::Readlink(at);
            if (rerr) return std::format("{}: can't read the symbolic link: {}", f, message(rerr));
            e.link_target = target.str();
            if (e.link_target.empty()) return std::format("the symbolic link \"{}\" has an empty target", f);
        } else if (!lerr && st->IsDir()) {
            e.directory = true;
        } else {
            // Its size, as std::filesystem::file_size gave it: an error
            // for anything but a regular file.
            auto [fi, serr] = os::Stat(at);
            if (serr) return std::format("{}: the output is missing: {}", f, message(serr));
            if (!fi->Mode().IsRegular()) {
                return std::format("{}: the output is missing: {}", f, std::make_error_code(fi->IsDir() ? std::errc::is_a_directory : std::errc::not_supported).message());
            }
            bytes += static_cast<std::uint64_t>(fi->Size());
        }
        entries.push_back(std::move(e));
    }
    {
        // An empty directory holds nothing, so no other entry lies below it.
        std::set<std::string> dirs;
        for (const auto& e : entries) {
            if (e.IsDirectory()) dirs.insert(e.path);
        }
        for (const auto& e : entries) {
            for (auto slash = e.path.find('/'); !dirs.empty() && slash != std::string::npos; slash = e.path.find('/', slash + 1)) {
                if (dirs.contains(e.path.substr(0, slash))) {
                    return std::format("the empty directory \"{}\" has the entry \"{}\" below it", e.path.substr(0, slash), e.path);
                }
            }
        }
    }
    if (auto e = CheckLinks(entries)) return e;
    // Room first, by evicting unheld artifacts (CACHE-001): within the limit,
    // and on the disk.
    makeRoom(bytes);
    if (auto free = freeBytes(dir_); free && *free < bytes) {
        {
            SizeLock lock(*this);
            lock.Add(-static_cast<std::int64_t>(evict(bytes - *free)));
        }
        if (auto again = freeBytes(dir_); again && *again < bytes) {
            return std::format("{}: the local cache is out of space: {} bytes needed, {} free", dir_, bytes, *again);
        }
    }

    const std::string tmp = filepath::Join(dir_, "tmp", std::format("{}-{}", os::Getpid(), util::RandomSuffix())).str();
    auto cleanup = [&] { (void)os::RemoveAll(tmp); };
    if (auto err = os::MkdirAll(join(tmp, "files"), 0777)) return std::format("{}: can't store in the local cache: {}", dir_, message(err));
    std::string manifest;
    // Each file's record, checked as it is stored (CACHE-001): nothing else
    // writes to tmp.
    std::map<std::string, Stamp> stamps;
    std::uint64_t stored = 0;  // the bytes it adds to the cache's size
    for (const auto& entry : entries) {
        const std::string& f = entry.path;
        const std::string to = filepath::Join(tmp, "files", f).str();
        (void)os::MkdirAll(filepath::Dir(to), 0777);
        if (entry.IsLink()) {
            // As a link in the cache too, where links can be made: "l
            // <target length> <target> <path>".
            if (!LinksUnavailable()) {
                MakeLinkedDirectory(entries, f, to);
                if (auto err = os::Symlink(entry.link_target, to)) {
                    cleanup();
                    return std::format("{}: can't store the symbolic link {}: {}", dir_, f, message(err));
                }
            }
            manifest += std::format("l {} {} {}\n", entry.link_target.size(), entry.link_target, f);
            continue;
        }
        if (entry.IsDirectory()) {
            // An empty directory (CACHE-005): "d <path>".
            if (auto err = os::MkdirAll(to, 0777)) {
                cleanup();
                return std::format("{}: can't store the empty directory {}: {}", dir_, f, message(err));
            }
            manifest += std::format("d {}\n", f);
            continue;
        }
        // No write permission for anyone (CACHE-001 rule 17): a file placed
        // in .jolt/out by hard link is the cache's file (ENGINE-004).
        if (auto err = copyFile(join(src, f), to, 0222)) {
            cleanup();
            return std::format("{}: the local cache is out of space or can't be written ({} bytes needed): {}", dir_, bytes, message(err));
        }
        auto before = stampOf(to);
        auto h = ident::HashFile(to);
        if (!h) {
            cleanup();
            return std::format("{}: can't read the stored file", to);
        }
        auto after = stampOf(to);
        if (before && after && *before == *after) stamps[f] = *after;
        bool exec = false;
        std::uint64_t size = 0;
        if (auto [fi, serr] = os::Stat(to); !serr) {
            exec = (fi->Mode() & 0100) != 0;
            size = static_cast<std::uint64_t>(fi->Size());
            stored += size;
        } else {
            // As std::filesystem::file_size's error value.
            size = static_cast<std::uint64_t>(-1);
        }
        manifest += std::format("{} {} {} {}\n", exec ? 1 : 0, size, ident::Hex(*h), f);
    }
    {
        (void)os::WriteFile(join(tmp, outputName), output, 0666);
        stored += static_cast<std::uint64_t>(writeStamps(join(tmp, checkedName), stamps)) + output.size() + manifest.size();
        if (os::WriteFile(join(tmp, manifestName), manifest, 0666)) {
            cleanup();
            return std::format("{}: the local cache is out of space ({} bytes needed)", dir_, bytes);
        }
    }
    // Visible only once complete: one rename. If another build stored the
    // same fingerprint meanwhile, its copy is kept. Counted before it is
    // visible, so that a crash leaves the counted size above the cache's,
    // and while the count is held, so that no walk comes in between.
    (void)os::MkdirAll(filepath::Dir(artifactDir(fp)), 0777);
    bool kept = true;
    {
        SizeLock lock(*this);
        lock.Add(static_cast<std::int64_t>(stored));
        if (os::Rename(tmp, artifactDir(fp))) {
            lock.Add(-static_cast<std::int64_t>(stored));
            kept = false;
        }
    }
    if (!kept) cleanup();
    touch(fp);
    return std::nullopt;
}

std::variant<Artifact, std::string> LocalCache::Read(const std::string& fp, bool use) {
    auto r = manifest(fp);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    Artifact a;
    a.files = *std::get<std::shared_ptr<const Manifest>>(r);
    a.output = util::ReadFile(join(artifactDir(fp), outputName)).value_or("");
    if (use) touch(fp);
    return a;
}

std::variant<std::shared_ptr<const LocalCache::Manifest>, std::string> LocalCache::manifest(const std::string& fp) {
    // A manifest never changes once stored (CACHE-INV-003): parsed once
    // per process, while the artifact is there.
    if (!util::IsRegularFile(join(artifactDir(fp), manifestName))) return std::format("{}: not in the local cache", fp);
    {
        std::lock_guard lock(memMu_);
        if (auto it = manifests_.find(fp); it != manifests_.end()) return it->second;
    }
    auto parsed = parseManifest(fp);
    if (auto* e = std::get_if<std::string>(&parsed)) return *e;
    auto m = std::make_shared<const Manifest>(std::move(std::get<std::vector<FileEntry>>(parsed)));
    std::lock_guard lock(memMu_);
    remember(fp);
    manifests_[fp] = m;
    return m;
}

void LocalCache::remember(const std::string& fp) {
    // The most recently parsed artifacts, at most MemoryEntries files of
    // them, so that a long-lived worker doesn't grow without bound.
    std::erase(order_, fp);
    order_.push_back(fp);
    std::size_t total = 0;
    for (const auto& f : order_) {
        if (auto it = manifests_.find(f); it != manifests_.end()) total += it->second->size();
    }
    while (order_.size() > 1 && total > MemoryEntries) {
        const std::string old = order_.front();
        order_.erase(order_.begin());
        if (auto it = manifests_.find(old); it != manifests_.end()) {
            total -= it->second->size();
            manifests_.erase(it);
        }
        stamps_.erase(old);
    }
}

std::variant<std::vector<FileEntry>, std::string> LocalCache::parseManifest(const std::string& fp) {
    auto m = util::ReadFile(join(artifactDir(fp), manifestName));
    if (!m) return std::format("{}: not in the local cache", fp);
    Artifact a;
    std::istringstream in(*m);
    std::string line;
    while (in.peek() != std::char_traits<char>::eof()) {
        if (in.peek() == 'l') {
            // A symbolic link (CACHE-004): its target by length, as it may
            // hold any byte but NUL.
            FileEntry e;
            std::size_t n = 0;
            in.get();
            in >> n;
            in.get();
            e.link_target.resize(n);
            in.read(e.link_target.data(), static_cast<std::streamsize>(n));
            in.get();
            std::getline(in, e.path);
            if (!in || e.link_target.empty() || e.path.empty()) return std::format("{}: the artifact's manifest is damaged", fp);
            a.files.push_back(std::move(e));
            continue;
        }
        if (in.peek() == 'd') {
            // An empty directory (CACHE-005): its path alone.
            FileEntry e;
            in.get();
            in.get();
            std::getline(in, e.path);
            if (!in || e.path.empty()) return std::format("{}: the artifact's manifest is damaged", fp);
            e.directory = true;
            a.files.push_back(std::move(e));
            continue;
        }
        if (!std::getline(in, line)) break;
        std::istringstream ls(line);
        int exec = 0;
        std::string hex;
        FileEntry e;
        ls >> exec >> e.size >> hex;
        std::getline(ls, e.path);
        if (!e.path.empty() && e.path[0] == ' ') e.path.erase(0, 1);
        if (hex.size() != 64) return std::format("{}: the artifact's manifest is damaged", fp);
        auto nibble = [](char c) { return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'; };
        for (std::size_t k = 0; k < 32; ++k) e.hash[k] = static_cast<std::uint8_t>(nibble(hex[2 * k]) * 16 + nibble(hex[2 * k + 1]));
        e.executable = exec != 0;
        a.files.push_back(std::move(e));
    }
    return std::move(a.files);
}

namespace {

// A clone of the file from at to, sharing its blocks until either is
// written (a reflink), with mode; an error where the file system holding
// both can't make one, and then nothing is left at to.
gopp::error cloneFile(const std::string& from, const std::string& to, os::FileMode mode) {
#if defined(__linux__)
    // FICLONE, which Btrfs and XFS can do (ENGINE-004 rule 15).
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_EXCL_, 0200);
    if (oerr) {
        (void)in->Close();
        return oerr;
    }
    gopp::error e = unix::IoctlFileClone(static_cast<int>(out->Fd()), static_cast<int>(in->Fd()));
    if (!e) e = out->Chmod(mode);
    (void)in->Close();
    if (auto cerr = out->Close(); !e) e = cerr;
    if (e) (void)os::Remove(to);
    return e;
#elif defined(__APPLE__)
    // clonefile(2), which APFS can do; it fails if to exists.
    if (auto err = unix::Clonefile(from, to, 0)) return err;
    if (auto err = os::Chmod(to, mode)) {
        (void)os::Remove(to);
        return err;
    }
    return nullptr;
#else
    // TODO: block cloning on ReFS (FSCTL_DUPLICATE_EXTENTS_TO_FILE), once
    // go++ has it for Windows; until then a hard link or a copy (ENGINE-004 rule 15).
    (void)from, (void)to, (void)mode;
    return syscall::ENOTSUP_;
#endif
}

// Puts the cache's file from at to: a hard link if place asks for one and
// one can be made, else a copy, which its owner may write. For .jolt/out
// (Place::out), first a clone where *clone says to try one, which it
// clears if the file system can't make one; *linked tells whether it
// placed a hard link, after taking the write permission from the cache's
// file if it had any, as an artifact stored before CACHE-001 rule 17 may.
gopp::error placeFile(const std::string& from, const std::string& to, LocalCache::Place place, bool* linked, bool* clone) {
    if (place == LocalCache::Place::link) {
        (void)os::Remove(to);
        if (!os::Link(from, to)) return nullptr;
    }
#if defined(__APPLE__)
    // A job's own copy of a dependency artifact, cloned where the file
    // system can (SANDBOX-001 rule 17, ADR-0020).
    if (place == LocalCache::Place::copy) {
        if (auto [fi, err] = os::Stat(from); !err) {
            (void)os::Remove(to);
            if (!cloneFile(from, to, fi->Mode().Perm() | 0200)) return nullptr;
        }
    }
#endif
    if (place == LocalCache::Place::out) {
        (void)os::Remove(to);
        auto [fi, err] = os::Stat(from);
        if (err) return err;
        const os::FileMode perm = fi->Mode().Perm();
        if (clone && *clone) {
            if (!cloneFile(from, to, perm | 0200)) return nullptr;
            *clone = false;
        }
        if (perm & 0222) (void)os::Chmod(from, perm & ~os::FileMode(0222));
        if (!os::Link(from, to)) {
            if (linked) *linked = true;
            return nullptr;
        }
    }
    return copyFile(from, to, 0, 0200);
}

}  // namespace

std::optional<std::string> LocalCache::placeEntry(const std::string& fp, const std::vector<FileEntry>& entries, const FileEntry& f, const std::string& to, Place place,
                                                  bool* linked, bool* clone) {
    const std::string from = filepath::Join(artifactDir(fp), "files", f.path).str();
    if (f.IsDirectory()) {
        // Created, empty (CACHE-005).
        if (auto [fi, err] = os::Lstat(from); err || !fi->IsDir()) {
            dropCorrupt(fp);
            return std::format("the artifact {} in the local cache is corrupt ({} isn't the empty directory its manifest lists); it was removed", fp,
                               f.path);
        }
        if (auto err = os::MkdirAll(to, 0777)) return std::format("{}: {}", to, message(err));
        return std::nullopt;
    }
    if (f.IsLink()) {
        // Recreated as a link with the same target (CACHE-004); where links
        // can't be made, which the cache then holds only in its manifest, a
        // copy of what it names.
        if (LinksUnavailable()) {
            const std::string files = join(artifactDir(fp), "files");
            return PlaceLinkCopy(entries, f.path, to, [&](const FileEntry& e) { return join(files, e.path); });
        }
        auto [stored, rerr] = filepath::Readlink(from);
        if (rerr || stored != f.link_target) {
            dropCorrupt(fp);
            return std::format("the artifact {} in the local cache is corrupt ({} isn't the symbolic link its manifest lists); it was removed", fp, f.path);
        }
        (void)os::MkdirAll(filepath::Dir(to), 0777);
        MakeLinkedDirectory(entries, f.path, to);
        if (auto lec = PlaceLink(f.link_target, to)) return std::format("{}: {}", to, lec.message());
        return std::nullopt;
    }
    (void)os::MkdirAll(filepath::Dir(to), 0777);
    // Into a job's staging directory, a link whose removal the stage
    // leaves to the cache, keeping the file's record (relink).
    if (std::string stage; place == Place::link && inStage(to, &stage)) {
        if (relink(fp, f.path, [&] {
                (void)os::Remove(to);
                return !os::Link(from, to);
            })) {
            std::lock_guard lock(linkMu_);
            if (auto it = staged_.find(stage); it != staged_.end()) it->second.push_back(StagedLink{fp, f.path, to});
            return std::nullopt;
        }
    }
    if (auto err = placeFile(from, to, place, linked, clone)) return std::format("{}: {}", to, message(err));
    return std::nullopt;
}

bool LocalCache::relink(const std::string& fp, const std::string& path, const std::function<bool()>& op) {
    const std::string from = join(FilesDir(fp), path);
    // One at a time in this process, so that each takes the record the
    // one before left. Any other change of the file since its record,
    // such as a job's write through its link, changes its change time too:
    // the file isn't as recorded just before, and is hashed again when it
    // is next read.
    std::lock_guard lock(linkMu_);
    auto pre = stampOf(from);
    if (!op()) return false;
    if (!pre) return true;
    std::optional<Stamp> rec;
    if (auto it = relinked_.find(fp); it != relinked_.end()) {
        if (auto r = it->second.stamps.find(path); r != it->second.stamps.end()) rec = r->second;
    }
    if (!rec) {
        std::lock_guard mem(memMu_);
        if (auto it = stamps_.find(fp); it != stamps_.end()) {
            if (auto r = it->second->find(path); r != it->second->end()) rec = r->second;
        }
    }
    if (!rec || *rec != *pre) return true;
    auto post = stampOf(from);
    if (!post || post->ino != pre->ino || post->size != pre->size || post->mtime != pre->mtime || post->ctime == pre->ctime) return true;
    auto [it, fresh] = relinked_.try_emplace(fp);
    if (fresh) it->second.written = time::Now().UnixNano();
    it->second.stamps[path] = *post;
    return true;
}

std::optional<FileStamp> LocalCache::relinkedStamp(const std::string& fp, const std::string& path) {
    std::lock_guard lock(linkMu_);
    auto it = relinked_.find(fp);
    if (it == relinked_.end()) return std::nullopt;
    auto r = it->second.stamps.find(path);
    if (r == it->second.stamps.end()) return std::nullopt;
    return r->second;
}

void LocalCache::forgetRelinked(const std::string& fp, const std::string& path) {
    std::lock_guard lock(linkMu_);
    if (auto it = relinked_.find(fp); it != relinked_.end()) it->second.stamps.erase(path);
}

bool LocalCache::inStage(const std::string& to, std::string* stage) {
    std::lock_guard lock(linkMu_);
    if (staged_.empty()) return false;
    for (auto slash = to.rfind('/'); slash != std::string::npos && slash > 0; slash = to.rfind('/', slash - 1)) {
        if (staged_.contains(to.substr(0, slash))) {
            *stage = to.substr(0, slash);
            return true;
        }
    }
    return false;
}

void LocalCache::unstage(const std::string& stage) {
    std::vector<StagedLink> links;
    {
        std::lock_guard lock(linkMu_);
        auto it = staged_.find(stage);
        if (it == staged_.end()) return;
        links = std::move(it->second);
        staged_.erase(it);
    }
    std::set<std::string> fps;
    for (const auto& l : links) {
        (void)relink(l.fp, l.path, [&] { return !os::Remove(l.at); });
        fps.insert(l.fp);
    }
    // Written now and then, not for each job: a large artifact's records
    // written for each of many jobs that stage a few of its files take
    // longer than the jobs.
    const std::int64_t now = time::Now().UnixNano();
    const std::int64_t interval = std::chrono::duration_cast<std::chrono::nanoseconds>(RelinkedWriteInterval).count();
    for (const auto& fp : fps) {
        bool due = false;
        {
            std::lock_guard lock(linkMu_);
            auto it = relinked_.find(fp);
            due = it != relinked_.end() && now - it->second.written >= interval;
        }
        if (due) writeRelinked(fp);
    }
}

void LocalCache::writeRelinked(const std::string& fp) {
    std::map<std::string, Stamp> merged;
    {
        std::lock_guard lock(linkMu_);
        auto it = relinked_.find(fp);
        if (it == relinked_.end()) return;
        merged = *knownStamps(fp);
        for (const auto& [p, st] : it->second.stamps) merged[p] = st;
        relinked_.erase(it);
        std::lock_guard mem(memMu_);
        if (manifests_.contains(fp)) stamps_[fp] = std::make_shared<const std::map<std::string, Stamp>>(merged);
    }
    adjustSize(writeStamps(join(artifactDir(fp), checkedName), merged));
}

LocalCache::~LocalCache() { Flush(); }

void LocalCache::Flush() {
    std::vector<std::string> fps;
    {
        std::lock_guard lock(linkMu_);
        for (const auto& [fp, r] : relinked_) fps.push_back(fp);
    }
    for (const auto& fp : fps) writeRelinked(fp);
}

std::string LocalCache::FilesDir(const std::string& fp) const { return join(artifactDir(fp), "files"); }

namespace {

// Whether f is at or below path (every entry if path is empty), as
// ExtractFile places them.
bool within(const FileEntry& f, const std::string& path) {
    if (path.empty() || f.path == path) return true;
    if (path.ends_with("/")) return f.path.starts_with(path);
    return f.path.starts_with(path + "/");
}

}  // namespace

std::optional<std::string> LocalCache::checkFiles(const std::string& fp, const std::vector<FileEntry>& entries,
                                                  const std::function<bool(const FileEntry&)>& want) {
    const std::string files = join(artifactDir(fp), "files");
    const std::string record = join(artifactDir(fp), checkedName);
    // The records this process knows, else those on disk; either way a
    // file is taken as it is only if its metadata is what was recorded.
    // Shared while nothing changes, copied once something does.
    std::shared_ptr<const std::map<std::string, Stamp>> known;
    {
        std::lock_guard lock(memMu_);
        if (auto it = stamps_.find(fp); it != stamps_.end()) known = it->second;
    }
    if (!known) known = std::make_shared<const std::map<std::string, Stamp>>(readStamps(record));
    std::optional<std::map<std::string, Stamp>> changed;
    for (const auto& f : entries) {
        if (!f.IsFile() || !want(f)) continue;
        const std::string from = files + "/" + f.path;
        auto now = stampOf(from);
        const auto& stamps = changed ? *changed : *known;
        if (now) {
            auto rec = relinkedStamp(fp, f.path);
            if (!rec) {
                if (auto it = stamps.find(f.path); it != stamps.end()) rec = it->second;
            }
            if (rec && *rec == *now) continue;
        }
        // Changed since its record, or never recorded: its content is
        // checked (CACHE-001).
        auto h = now ? ident::HashFile(from) : std::nullopt;
        if (now) hashed_ += now->size;
        if (!h || *h != f.hash) {
            // Corrupt: removed, so that a later build rebuilds it.
            dropCorrupt(fp);
            return std::format("the artifact {} in the local cache is corrupt ({} doesn't match its hash); it was removed", fp, f.path);
        }
        if (!changed) changed = *known;
        auto after = stampOf(from);
        if (after && *after == *now && !racy(*after)) {
            (*changed)[f.path] = *after;
        } else {
            changed->erase(f.path);
        }
        forgetRelinked(fp, f.path);
    }
    if (changed) {
        adjustSize(writeStamps(record, *changed));
        known = std::make_shared<const std::map<std::string, Stamp>>(std::move(*changed));
    }
    std::lock_guard lock(memMu_);
    if (manifests_.contains(fp)) stamps_[fp] = std::move(known);
    return std::nullopt;
}

std::optional<std::string> LocalCache::Check(const std::string& fp, const std::string& path) {
    // The parsed manifest itself, without a copy of its entries.
    auto m = manifest(fp);
    if (auto* e = std::get_if<std::string>(&m)) return *e;
    touch(fp);
    return checkFiles(fp, *std::get<std::shared_ptr<const Manifest>>(m), [&](const FileEntry& f) { return within(f, path); });
}

std::optional<std::string> LocalCache::Extract(const std::string& fp, const std::string& dest, Place place) {
    // The parsed manifest itself: neither a copy of its entries nor a read
    // of the job's output, which placing doesn't need; a use (CACHE-001).
    auto m = manifest(fp);
    if (auto* e = std::get_if<std::string>(&m)) return *e;
    touch(fp);
    const std::shared_ptr<const Manifest> parsed = std::get<std::shared_ptr<const Manifest>>(m);
    const struct {
        const Manifest& files;
    } a{*parsed};
    if (auto e = checkFiles(fp, a.files, [](const FileEntry&) { return true; })) return e;
    for (const auto& f : a.files) {
        if (auto e = placeEntry(fp, a.files, f, join(dest, f.path), place)) return e;
    }
    return std::nullopt;
}

namespace {

std::vector<std::string> pathParts(const std::string& p) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t slash = p.find('/', k);
        if (slash == std::string::npos) slash = p.size();
        if (slash > k) out.push_back(p.substr(k, slash - k));
        k = slash + 1;
    }
    return out;
}

// Where what a placed link names may be placed (CACHE-004 rule 9): below
// the directory that stands for the artifact's root, if dest ends with
// path, as where an artifact's files are placed by name it does; else
// below dest, for a directory, or beside it, for a file.
std::string fenceOf(const std::string& dest, const std::string& path, bool directory) {
    const std::string d = filepath::Clean(dest).str();
    std::vector<std::string> dp = pathParts(d), pp = pathParts(path);
    if (pp.size() <= dp.size() && std::equal(pp.rbegin(), pp.rend(), dp.rbegin())) {
        std::string root = d.starts_with("/") ? "/" : "";
        for (std::size_t k = 0; k + pp.size() < dp.size(); ++k) root = root.empty() || root == "/" ? root + dp[k] : root + "/" + dp[k];
        return root.empty() ? std::string(".") : root;
    }
    return directory ? d : filepath::Dir(d).str();
}

bool inside(const std::string& p, const std::string& dir) {
    if (dir == "." && !p.starts_with("/") && p != ".." && !p.starts_with("../")) return true;
    return p == dir || p.starts_with(dir == "/" ? dir : dir + "/");
}

}  // namespace

std::optional<std::string> LocalCache::ExtractFile(const std::string& fp, const std::string& path, const std::string& dest, Place place,
                                                   std::vector<Linked>* linked) {
    // The parsed manifest itself: neither a copy of its entries nor a read
    // of the job's output, which placing doesn't need; a use (CACHE-001).
    auto m = manifest(fp);
    if (auto* e = std::get_if<std::string>(&m)) return *e;
    touch(fp);
    const std::shared_ptr<const Manifest> parsed = std::get<std::shared_ptr<const Manifest>>(m);
    const struct {
        const Manifest& files;
    } a{*parsed};
    // What it places: the entry at path, or every entry below a directory
    // output, or below "", the whole output, as the dir of a file at its
    // top (DSL-002).
    std::vector<std::pair<const FileEntry*, std::string>> placed;
    const bool directory = path.empty() || path.ends_with("/");
    if (directory) {
        (void)os::MkdirAll(dest, 0777);
        for (const auto& f : a.files) {
            if (f.path.starts_with(path)) placed.emplace_back(&f, join(dest, f.path.substr(path.size())));
        }
    } else {
        for (const auto& f : a.files) {
            if (f.path == path) placed.emplace_back(&f, dest);
        }
        // A directory inside a directory output, named without its trailing
        // "/", as the path operator gives it: install/ / "include/eigen3"
        // (DSL-002).
        if (placed.empty() && !path.empty() && std::any_of(a.files.begin(), a.files.end(), [&](const auto& f) { return f.path.starts_with(path + "/"); })) {
            return ExtractFile(fp, path + "/", dest, place);
        }
        if (placed.empty()) return std::format("the artifact {} has no file {}", fp, path);
    }
    // And what each link among them names, from the same artifact, where
    // its target finds it, with the links it leads through, and so on for
    // the links placed so (CACHE-004 rule 9).
    if (std::any_of(placed.begin(), placed.end(), [](const auto& p) { return p.first->IsLink(); })) {
        std::map<std::string, const FileEntry*> byPath;
        for (const auto& f : a.files) byPath.emplace(f.path, &f);
        std::set<std::string> where;
        for (const auto& [f, to] : placed) where.insert(filepath::Clean(to).str());
        const std::string fence = fenceOf(dest, path, directory);
        for (std::size_t k = 0; k < placed.size(); ++k) {
            if (!placed[k].first->IsLink()) continue;
            const std::string dir = filepath::Dir(placed[k].second).str();
            for (const auto& need : LinkNeeds(a.files, placed[k].first->path)) {
                auto e = byPath.find(need.path);
                if (e == byPath.end()) continue;  // a directory no entry lists, made for what is below it
                std::string to = filepath::Clean(filepath::Join(dir, need.at)).str();
                if (!inside(to, fence) || !where.insert(to).second) continue;
                placed.emplace_back(e->second, to);
            }
        }
    }
    // Its files are checked first; where links can't be made, all of them,
    // as a link's copy may name any (CACHE-004).
    std::set<std::string> paths;
    for (const auto& [f, to] : placed) paths.insert(f->path);
    if (auto e = checkFiles(fp, a.files, [&](const FileEntry& f) { return LinksUnavailable() || paths.contains(f.path); })) return e;
    bool clone = place == Place::out;
    std::vector<std::string> links;  // the files placed by hard link
    std::optional<std::string> failed;
    for (const auto& [f, to] : placed) {
        bool link = false;
        failed = placeEntry(fp, a.files, *f, to, place, &link, &clone);
        if (failed) break;
        if (!link) continue;
        links.push_back(f->path);
        if (linked) linked->push_back(Linked{f->path, to});
    }
    // A hard link changes the cache's file's change time, and taking away
    // its write permission too: the record gets the new one, as nothing
    // else changed the file since checkFiles found it as its record says
    // (CACHE-001 rule 11).
    if (!links.empty()) {
        const std::string files = FilesDir(fp);
        updateStamps(fp, [&](std::map<std::string, Stamp>& stamps) {
            bool changed = false;
            for (const auto& p : links) {
                auto it = stamps.find(p);
                auto now = stampOf(join(files, p));
                if (it == stamps.end() || !now || now->ino != it->second.ino || now->size != it->second.size || now->mtime != it->second.mtime) continue;
                if (it->second.ctime != now->ctime) it->second.ctime = now->ctime, changed = true;
            }
            return changed;
        });
    }
    return failed;
}

std::shared_ptr<const std::map<std::string, FileStamp>> LocalCache::knownStamps(const std::string& fp) {
    {
        std::lock_guard lock(memMu_);
        if (auto it = stamps_.find(fp); it != stamps_.end()) return it->second;
    }
    return std::make_shared<const std::map<std::string, Stamp>>(readStamps(join(artifactDir(fp), checkedName)));
}

void LocalCache::updateStamps(const std::string& fp, const std::function<bool(std::map<std::string, FileStamp>&)>& f) {
    std::map<std::string, Stamp> stamps = *knownStamps(fp);
    if (!f(stamps)) return;
    adjustSize(writeStamps(join(artifactDir(fp), checkedName), stamps));
    std::lock_guard lock(memMu_);
    if (manifests_.contains(fp)) stamps_[fp] = std::make_shared<const std::map<std::string, Stamp>>(std::move(stamps));
}

void LocalCache::RemovePlaced(const std::string& fp, const Linked& l) {
    if (!validFingerprint(fp) || l.path.empty() || l.path.find("..") != std::string::npos) {
        (void)os::Remove(l.at);
        return;
    }
    // The records of the artifact's files, read once for the links of the
    // artifact removed one after another, not once per link.
    std::lock_guard lock(unlinkedMu_);
    if (!unlinked_ || unlinked_->fp != fp) unlinked_ = Unlinked{fp, *knownStamps(fp)};
    auto& stamps = unlinked_->stamps;
    // Only a file that is the cache's file, as its record says: any other
    // change since is found when the file is read again.
    auto at = stampOf(l.at);
    auto rec = stamps.find(l.path);
    (void)os::Remove(l.at);
    if (!at || rec == stamps.end() || *at != rec->second) return;
    const std::string file = join(FilesDir(fp), l.path);
    auto now = stampOf(file);
    if (!now || now->ino != rec->second.ino || now->size != rec->second.size || now->mtime != rec->second.mtime) return;
    if (rec->second.ctime == now->ctime) return;
    rec->second.ctime = now->ctime;
    // Appended to the records, where a later line for a path replaces an
    // earlier one (readStamps): the new record is there at once, without
    // writing every record of a large artifact again for each of its files.
    // The next rewrite (writeStamps) drops the earlier line.
    const std::string line = std::format("{} {} {} {} {}\n", now->ino, now->size, now->mtime, now->ctime, l.path);
    auto [f, err] = os::OpenFile(join(artifactDir(fp), checkedName), os::O_WRONLY_ | os::O_APPEND_, 0);
    if (err) return;
    // Counted once written, as every record (CACHE-001 rule 8): a walk in
    // between counts it twice, never not at all.
    if (auto [n, werr] = f->WriteString(line); n > 0) adjustSize(static_cast<std::int64_t>(n));
    (void)f->Close();
    std::lock_guard mem(memMu_);
    stamps_.erase(fp);  // read again, with the line, when next needed
}

namespace {

// One record per block: a line "<hash> <path>" per header, then "--".
std::vector<LocalCache::IncludeRecord> parseRecords(std::string_view text) {
    std::vector<LocalCache::IncludeRecord> out;
    LocalCache::IncludeRecord cur;
    while (!text.empty()) {
        std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (line == "--") {
            out.push_back(std::move(cur));
            cur.clear();
            continue;
        }
        if (line.size() < 66 || line[64] != ' ') continue;
        // Lower-case hex digits' values, and -1 for any other byte.
        static constexpr auto hexValue = [] {
            std::array<std::int8_t, 256> t{};
            t.fill(-1);
            for (int c = '0'; c <= '9'; ++c) t[c] = static_cast<std::int8_t>(c - '0');
            for (int c = 'a'; c <= 'f'; ++c) t[c] = static_cast<std::int8_t>(c - 'a' + 10);
            return t;
        }();
        ident::ReadHeader h;
        int bad = 0;
        for (std::size_t k = 0; k < 32; ++k) {
            const int hi = hexValue[static_cast<unsigned char>(line[2 * k])], lo = hexValue[static_cast<unsigned char>(line[2 * k + 1])];
            bad |= hi | lo;
            h.hash[k] = static_cast<std::uint8_t>(hi * 16 + lo);
        }
        if (bad < 0) continue;
        h.path = std::string(line.substr(65));
        cur.push_back(std::move(h));
    }
    return out;
}

// A digest of a record, to know it again (FNV-1a, 64 bits).
std::uint64_t recordDigest(const LocalCache::IncludeRecord& r) {
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](const void* p, std::size_t n) {
        for (std::size_t k = 0; k < n; ++k) h = (h ^ static_cast<const unsigned char*>(p)[k]) * 1099511628211ULL;
    };
    for (const auto& header : r) {
        mix(header.hash.data(), header.hash.size());
        mix(header.path.data(), header.path.size());
        mix("\n", 1);
    }
    return h;
}

std::string recordsFile(const std::string& dir, const std::string& base) { return filepath::Join(dir, "includes", base.substr(0, 2), base).str(); }

// The stamp of an open file (CACHE-001's file record).
std::optional<Stamp> stampOfFd(gopp::os::File& f) {
    files::Stat_t st;
    if (files::Fstat(f, &st) || (st.Mode & syscall::S_IFMT_) != syscall::S_IFREG_) return std::nullopt;
    Stamp s;
    s.ino = st.Ino;
    s.size = static_cast<std::uint64_t>(st.Size);
    s.mtime = files::ModTimeNs(st);
    s.ctime = files::ChangeTimeNs(st);
    return s;
}

}  // namespace

std::vector<LocalCache::IncludeRecord> LocalCache::IncludeRecords(const std::string& base) {
    const std::string file = recordsFile(dir_, base);
    auto [f, err] = os::Open(file);
    if (err) return {};
    auto stamp = stampOfFd(*f);
    auto [data, rerr] = io::ReadAll(*f);
    (void)f->Close();
    if (rerr) return {};
    auto records = parseRecords(asStringView(data));
    // What this process read, so that matching the first record again
    // needn't read the file again (MatchedIncludeRecord).
    std::lock_guard lock(recMu_);
    if (recordsSeen_.size() >= MaxRecordsSeen) recordsSeen_.clear();
    if (stamp && !records.empty()) recordsSeen_[base] = RecordsSeen{*stamp, recordDigest(records.front())};
    else recordsSeen_.erase(base);
    return records;
}

namespace {

// Rewrites the records in file with f, atomically, holding a lock on the
// records file so that concurrent builds don't lose each other's records;
// if f changes nothing, only marks them as used now (CACHE-001 rule 9). The
// change of the file's size: what it adds to the cache's.
std::int64_t updateRecords(const std::string& file, const std::function<bool(std::vector<LocalCache::IncludeRecord>&)>& f) {
    (void)os::MkdirAll(filepath::Dir(file), 0777);
    // Flock without LOCK_NB_ waits as a blocking call, which hands the P
    // to another thread meanwhile.
    auto [lock, lerr] = os::OpenFile(file + ".lock", os::O_RDWR_ | os::O_CREATE_, 0600);
    if (!lerr) (void)files::Flock(*lock, files::LOCK_EX);
    auto was = util::ReadFile(file);
    std::vector<LocalCache::IncludeRecord> records = parseRecords(was.value_or(""));
    std::int64_t delta = 0;
    if (!f(records) && was) {
        (void)os::Chtimes(file, time::Time{}, time::Now());
    } else {
        std::string out;
        for (const auto& r : records) {
            for (const auto& h : r) out += ident::Hex(h.hash) + ' ' + h.path + '\n';
            out += "--\n";
        }
        const std::string tmp = file + ".tmp";
        if (!os::WriteFile(tmp, out, 0666) && !os::Rename(tmp, file)) {
            delta = static_cast<std::int64_t>(out.size()) - static_cast<std::int64_t>(was ? was->size() : 0);
        }
    }
    if (!lerr) (void)lock->Close();
    return delta;
}

}  // namespace

void LocalCache::AddIncludeRecord(const std::string& base, IncludeRecord record) {
    {
        std::lock_guard lock(recMu_);
        recordsSeen_.erase(base);
    }
    adjustSize(updateRecords(recordsFile(dir_, base), [&](std::vector<IncludeRecord>& rs) {
        std::erase(rs, record);
        rs.insert(rs.begin(), std::move(record));
        if (rs.size() > MaxIncludeRecords) rs.resize(MaxIncludeRecords);
        return true;
    }));
}

void LocalCache::MatchedIncludeRecord(const std::string& base, const IncludeRecord& record) {
    const std::string file = recordsFile(dir_, base);
    {
        // The first record of the file this process read, still as it was:
        // nothing to move, only a use to mark (CACHE-001 rule 9).
        std::optional<RecordsSeen> seen;
        {
            std::lock_guard lock(recMu_);
            if (auto it = recordsSeen_.find(base); it != recordsSeen_.end()) seen = it->second;
        }
        if (seen && seen->first == recordDigest(record) && stampOf(file) == seen->stamp) {
            if (!os::Chtimes(file, time::Time{}, time::Now())) {
                // The same file, with its new times: the next match of the
                // same record is marked used the same way.
                if (auto now = stampOf(file); now && now->ino == seen->stamp.ino && now->size == seen->stamp.size) {
                    std::lock_guard lock(recMu_);
                    if (auto it = recordsSeen_.find(base); it != recordsSeen_.end() && it->second.stamp == seen->stamp) it->second.stamp = *now;
                }
                return;
            }
        }
    }
    {
        std::lock_guard lock(recMu_);
        recordsSeen_.erase(base);
    }
    adjustSize(updateRecords(file, [&](std::vector<IncludeRecord>& rs) {
        auto it = std::find(rs.begin(), rs.end(), record);
        if (it == rs.end() || it == rs.begin()) return false;
        IncludeRecord r = std::move(*it);
        rs.erase(it);
        rs.insert(rs.begin(), std::move(r));
        return true;
    }));
}

std::optional<LocalCache::RecordsMark> LocalCache::IncludeRecordsMark(const std::string& base) const {
    auto s = stampOf(recordsFile(dir_, base));
    if (!s) return std::nullopt;
    return RecordsMark{s->ino, s->size};
}

bool LocalCache::UseIncludeRecords(const std::string& base, const RecordsMark& mark) {
    const std::string file = recordsFile(dir_, base);
    auto s = stampOf(file);
    if (!s || s->ino != mark.ino || s->size != mark.size) return false;
    return !os::Chtimes(file, time::Time{}, time::Now());
}

void LocalCache::Hold(const std::string& fp, const std::string& build) {
    const std::string holds = filepath::Join(dir_, "holds", fp).str();
    (void)os::MkdirAll(holds, 0777);
    (void)os::WriteFile(join(holds, build), "", 0666);
}

void LocalCache::Release(const std::string& fp, const std::string& build) {
    const std::string holds = filepath::Join(dir_, "holds", fp).str();
    (void)os::Remove(join(holds, build));
    (void)os::Remove(holds);  // only if empty
}

bool LocalCache::held(const std::string& fp) const {
    const std::string holds = filepath::Join(dir_, "holds", fp).str();
    auto [entries, err] = os::ReadDir(holds);
    if (entries.empty()) return false;
    const time::Time now = time::Now();
    const auto expiry = std::chrono::duration_cast<std::chrono::nanoseconds>(HoldExpiry).count();
    for (const auto& e : entries) {
        auto [fi, serr] = os::Stat(join(holds, e->Name()));
        if (!serr && now.Sub(fi->ModTime()).Nanoseconds() < expiry) return true;
    }
    return false;
}

namespace {

// The bytes of the regular files below dir, which aren't followed through
// links, as a recursive_directory_iterator counted them.
std::uint64_t regularBytes(const std::string& dir) {
    std::uint64_t size = 0;
    (void)filepath::WalkDir(dir, [&](std::string_view, const ptr<fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (!d->Type().IsRegular()) return nullptr;
        if (auto [fi, ierr] = d->Info(); !ierr) size += static_cast<std::uint64_t>(fi->Size());
        return nullptr;
    });
    return size;
}

}  // namespace

std::string LocalCache::RootDir(const std::string& name) const { return filepath::Join(dir_, "roots", name).str(); }

std::optional<std::string> LocalCache::PlaceTree(const std::string& from, const std::string& to) {
    bool clone = true;
    std::optional<std::string> failed;
    auto err = filepath::WalkDir(from, [&](std::string_view path, const ptr<fs::DirEntry>& d, gopp::error werr) -> gopp::error {
        if (werr) return werr;
        const std::string p(path);
        const std::string rel = p.size() > from.size() ? p.substr(from.size() + 1) : std::string();
        const std::string at = rel.empty() ? to : join(to, rel);
        const auto type = d->Type();
        if (type.IsDir()) {
            if (auto e = os::MkdirAll(at, 0777)) failed = std::format("{}: {}", at, message(e));
        } else if (type & os::ModeSymlink) {
            auto [target, rerr] = filepath::Readlink(p);
            if (rerr) failed = std::format("{}: {}", p, message(rerr));
            else if (auto lec = PlaceLink(target.str(), at)) failed = std::format("{}: {}", at, lec.message());
        } else if (type.IsRegular()) {
            if (auto e = placeFile(p, at, Place::out, nullptr, &clone)) failed = std::format("{}: {}", at, message(e));
        }
        // Devices, sockets and pipes aren't placed.
        return failed ? fs::SkipAll : gopp::error(nullptr);
    });
    if (failed) return failed;
    if (err) return std::format("{}: {}", from, message(err));
    return std::nullopt;
}

namespace {

// A root in use: its directory open with a shared lock, until destroyed.
struct RootUse {
    ptr<os::File> dir;
    ~RootUse() {
        if (dir) (void)dir->Close();
    }
};

// Marks a root directory as used now, as touch marks an artifact.
void touchRoot(const std::string& at) { markUsed(at); }

}  // namespace

std::optional<std::string> LocalCache::PlaceRoot(const std::string& name, const std::string& from) {
    if (!validFingerprint(name)) return std::format("not an image digest: {}", name);
    const std::string at = RootDir(name);
    // Used now, before it is visible: eviction doesn't take it for the
    // least recently used.
    touchRoot(from);
    (void)os::MkdirAll(filepath::Dir(at), 0777);
    // Counted before it is visible, as a stored artifact is (CACHE-001 rule
    // 15).
    const auto bytes = static_cast<std::int64_t>(regularBytes(from));
    SizeLock lock(*this);
    lock.Add(bytes);
    if (os::Rename(from, at)) {
        lock.Add(-bytes);  // another job placed it first: that one is kept
        if (!util::IsDirectory(at)) return std::format("can't place the root {}", at);
    }
    return std::nullopt;
}

std::shared_ptr<void> LocalCache::UseRoot(const std::string& name) {
    if (!validFingerprint(name)) return nullptr;
    const std::string at = RootDir(name);
    auto [d, err] = os::Open(at);
    if (err) return nullptr;
    auto use = std::make_shared<RootUse>();
    use->dir = d;
    // Waits while removeRoot moves it away. Where the file system has no
    // locks, it is used without one.
    (void)files::Flock(*d, files::LOCK_SH);
    // Still the directory at its path, not one moved away meanwhile.
    auto [now, serr] = os::Stat(at);
    auto [mine, merr] = d->Stat();
    if (serr || merr || !os::SameFile(now, mine)) return nullptr;
    touchRoot(at);
    return use;
}

std::optional<std::uint64_t> LocalCache::removeRoot(const std::string& name) {
    const std::string at = RootDir(name);
    auto [d, err] = os::Open(at);
    if (err) return 0;
    RootUse locked{d};
    // A job that uses it holds a shared lock: kept.
    if (files::Flock(*d, files::LOCK_EX | files::LOCK_NB) == syscall::EWOULDBLOCK_) return std::nullopt;
    const std::uint64_t size = regularBytes(at);
    // Out of its path while locked, so that a job that waits for it finds
    // it gone and unpacks it again; then removed, beside the cache's partial
    // data, which Open removes if this process dies meanwhile.
    const std::string gone = filepath::Join(dir_, "tmp", std::format("{}-root-{}", os::Getpid(), util::RandomSuffix())).str();
    if (os::Rename(at, gone)) return 0;
    (void)os::RemoveAll(gone);
    return size;
}

namespace {

// Removes the tree at p. A directory that a job left without write
// permission (a Go module cache's, for one) is made writable to its owner
// first, so that its entries can be removed too.
void removeTree(const std::string& p) {
    if (!os::RemoveAll(p)) return;
    (void)filepath::WalkDir(p, [](std::string_view at, const ptr<fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (!err && d->IsDir()) (void)os::Chmod(std::string(at), 0700);
        return nullptr;
    });
    (void)os::RemoveAll(p);
}

}  // namespace

Stage::~Stage() {
    if (unstage_) unstage_();
    // Removed while held; released only then, so that no other process
    // removes it at the same time.
    removeTree(path_);
    lock_.reset();
}

#if defined(_WIN32)

namespace {

// Windows can't lock a directory (LockFileEx locks a file's bytes), so a
// staging directory is held through a lock file beside it,
// <stage>.stage-lock, locked from before the directory appears until it
// has been removed (CACHE-001 rule 16): the system releases the lock when
// the process ends, however it ends.
constexpr std::string_view StageLockSuffix = ".stage-lock";

struct StageLock {
    ptr<os::File> file;
    std::string path;
    ~StageLock() {
        if (file) (void)file->Close();
        // Unheld now; whoever removes it, it is gone.
        (void)os::Remove(path);
    }
};

// The lock file of the staging directory at path, held; nothing if another
// process holds it or it can't be opened.
std::shared_ptr<StageLock> holdStage(const std::string& path) {
    const std::string at = path + std::string(StageLockSuffix);
    auto [f, err] = os::OpenFile(at, os::O_RDWR_ | os::O_CREATE_, 0600);
    if (err) return nullptr;
    if (files::Flock(*f, files::LOCK_EX | files::LOCK_NB)) {
        (void)f->Close();
        return nullptr;
    }
    auto held = std::make_shared<StageLock>();
    held->file = f;
    held->path = at;
    return held;
}

}  // namespace

std::variant<std::unique_ptr<Stage>, std::string> LocalCache::NewStage(const std::string& path, std::initializer_list<const char*> dirs) {
    // Held before it exists: no process can find it at path unheld and
    // take it for a leftover. Made in the cache's tmp/ (partial data,
    // which Open leaves while this process runs), then moved into place.
    if (auto err = os::MkdirAll(filepath::Dir(path).str(), 0777)) return message(err);
    auto held = holdStage(path);
    if (!held) return std::format("can't lock {}{}", path, StageLockSuffix);
    const std::string tmp = filepath::Join(dir_, "tmp", std::format("{}-stage-{}", os::Getpid(), util::RandomSuffix())).str();
    gopp::error err = os::MkdirAll(tmp, 0777);
    for (const char* sub : dirs) {
        if (err) break;
        err = os::MkdirAll(join(tmp, sub), 0777);
    }
    if (!err) err = os::Rename(tmp, path);
    if (err) {
        (void)os::RemoveAll(tmp);
        return message(err);
    }
    {
        std::lock_guard lock(linkMu_);
        staged_[path];
    }
    std::weak_ptr<LocalCache*> self = self_;
    return std::make_unique<Stage>(path, std::move(held), [self, path] {
        if (auto c = self.lock()) (*c)->unstage(path);
    });
}

std::uint64_t LocalCache::ReclaimStages() {
    std::uint64_t freed = 0;
    for (const std::string& where : {join(dir_, "jobs"), filepath::Join(dir_, "worker", "jobs").str()}) {
        auto [entries, err] = os::ReadDir(where);
        for (const auto& e : entries) {
            const std::string name = e->Name().str();
            if (!e->IsDir()) {
                // The lock file of a stage that is gone, left by a process
                // that ended between removing the stage and its lock file.
                if (!name.ends_with(StageLockSuffix)) continue;  // a file a job reads through, not a stage's
                const std::string stage = join(where, name.substr(0, name.size() - StageLockSuffix.size()));
                if (auto [fi, serr] = os::Lstat(stage); !serr) continue;  // its stage's, below
                (void)holdStage(stage);  // removed when released, if no process holds it
                continue;
            }
            const std::string at = join(where, name);
            // A process holds it: kept.
            auto held = holdStage(at);
            if (!held) continue;
            freed += regularBytes(at);
            removeTree(at);
        }
    }
    return freed;
}

#else

std::variant<std::unique_ptr<Stage>, std::string> LocalCache::NewStage(const std::string& path, std::initializer_list<const char*> dirs) {
    // Made and locked as the cache's partial data, which Open leaves while
    // this process runs, then moved into place held: no process can find
    // it at path before it is held, and take it for a leftover.
    const std::string tmp = filepath::Join(dir_, "tmp", std::format("{}-stage-{}", os::Getpid(), util::RandomSuffix())).str();
    if (auto err = os::MkdirAll(tmp, 0777)) return message(err);
    auto [d, oerr] = os::Open(tmp);
    if (oerr) {
        (void)os::RemoveAll(tmp);
        return message(oerr);
    }
    auto held = std::make_shared<RootUse>();
    held->dir = d;
    // Where the file system has no locks it is used without one, and no
    // process can take one to find it unheld either (ReclaimStages).
    (void)files::Flock(*d, files::LOCK_EX | files::LOCK_NB);
    gopp::error err;
    for (const char* sub : dirs) {
        if (auto e = os::MkdirAll(join(tmp, sub), 0777)) err = e;
    }
    if (!err) err = os::MkdirAll(filepath::Dir(path).str(), 0777);
    if (!err) err = os::Rename(tmp, path);
    if (err) {
        (void)os::RemoveAll(tmp);
        return message(err);
    }
    {
        std::lock_guard lock(linkMu_);
        staged_[path];
    }
    std::weak_ptr<LocalCache*> self = self_;
    return std::make_unique<Stage>(path, std::move(held), [self, path] {
        if (auto c = self.lock()) (*c)->unstage(path);
    });
}

std::uint64_t LocalCache::ReclaimStages() {
    std::uint64_t freed = 0;
#if defined(__linux__)
    std::optional<std::variant<sandbox::ImageIds, std::string>> imageIds;  // the machine's, once needed
#endif
    for (const std::string& where : {join(dir_, "jobs"), filepath::Join(dir_, "worker", "jobs").str()}) {
        auto [entries, err] = os::ReadDir(where);
        for (const auto& e : entries) {
            if (!e->IsDir()) continue;  // a file a job reads through, not a stage
            const std::string at = join(where, e->Name());
            auto [d, oerr] = os::Open(at);
            if (oerr) continue;
            RootUse locked{d};
            // A process holds it, or the file system has no locks and
            // nothing says it isn't held: kept.
            if (files::Flock(*d, files::LOCK_EX | files::LOCK_NB)) continue;
            // Still the directory at its path, not one removed meanwhile by
            // the process that held it.
            auto [now, serr] = os::Lstat(at);
            auto [mine, merr] = d->Stat();
            if (serr || merr || !os::SameFile(now, mine)) continue;
            freed += regularBytes(at);
            removeTree(at);
#if defined(__linux__)
            // What a Dockerfile RUN step's sandbox left with the image's
            // ids, the user's subordinate ids, when its process was killed:
            // removed as root of a user namespace that maps them, as the
            // step's init would have (ADR-0022), still held.
            if (auto [fi, lerr] = os::Lstat(at); !lerr) {
                if (!imageIds) imageIds = sandbox::MachineImageIds();
                if (const auto* ids = std::get_if<sandbox::ImageIds>(&*imageIds)) (void)sandbox::RemoveWithImageIds(at, *ids);
            }
#endif
        }
    }
    return freed;
}

#endif  // _WIN32

std::optional<std::uint64_t> LocalCache::Remove(const std::string& fp) {
    if (!validFingerprint(fp)) return 0;
    if (held(fp)) return std::nullopt;
    return removeArtifact(fp);
}

std::uint64_t LocalCache::removeArtifact(const std::string& fp) {
    // Out of the artifacts, and out of the count, at once while the count
    // is held, so that no walk counts it in between; then removed, beside
    // the cache's partial data, which Open removes if this process dies
    // meanwhile.
    const std::string gone = filepath::Join(dir_, "tmp", std::format("{}-gone-{}", os::Getpid(), util::RandomSuffix())).str();
    std::uint64_t size = 0;
    {
        SizeLock lock(*this);
        size = regularBytes(artifactDir(fp));
        if (os::Rename(artifactDir(fp), gone)) {
            // Not there; or not movable: removed where it is.
            (void)os::RemoveAll(artifactDir(fp));
            if (util::IsDirectory(artifactDir(fp))) return 0;
        }
        lock.Add(-static_cast<std::int64_t>(size));
    }
    {
        std::lock_guard lock(linkMu_);
        relinked_.erase(fp);
    }
    (void)os::RemoveAll(gone);
    return size;
}

void LocalCache::dropCorrupt(const std::string& fp) { (void)removeArtifact(fp); }

void LocalCache::RemoveIncludeRecords(const std::string& base) {
    const std::string file = recordsFile(dir_, base);
    SizeLock lock(*this);
    files::Stat_t st;
    if (files::Lstat(file, &st) || os::Remove(file)) return;
    if ((st.Mode & syscall::S_IFMT_) == syscall::S_IFREG_) lock.Add(-static_cast<std::int64_t>(st.Size));
}

LocalCache::Removed LocalCache::RemoveAll() {
    Removed out;
    std::vector<std::string> fps;
    const std::string artifacts = join(dir_, "artifacts");
    auto [prefixes, err] = os::ReadDir(artifacts);
    for (const auto& a : prefixes) {
        auto [names, err2] = os::ReadDir(join(artifacts, a->Name()));
        for (const auto& b : names) fps.push_back(b->Name().str());
    }
    for (const auto& fp : fps) {
        if (auto n = Remove(fp)) out.freed += *n;
        else out.held.push_back(fp);
    }
    (void)os::RemoveAll(join(dir_, "includes"));
    // The kept evaluations (ENGINE-020 rule 7).
    out.freed += regularBytes(join(dir_, "kept"));
    (void)os::RemoveAll(join(dir_, "kept"));
    // The staging directories that no process holds (CACHE-001).
    out.freed += ReclaimStages();
    // The roots of images, unless a job uses one (SANDBOX-008).
    auto [roots, rerr] = os::ReadDir(join(dir_, "roots"));
    for (const auto& r : roots) {
        if (auto n = removeRoot(r->Name().str())) out.freed += *n;
        else out.in_use.push_back(RootDir(r->Name().str()));
    }
    // What is left, counted again.
    SizeLock lock(*this);
    lock.Write(SizeRecord{Size(), time::Now().UnixNano()});
    return out;
}

std::uint64_t LocalCache::Size() {
    return regularBytes(join(dir_, "artifacts")) + regularBytes(join(dir_, "includes")) + regularBytes(join(dir_, "roots")) + regularBytes(join(dir_, "kept"));
}

std::uint64_t LocalCache::evict(std::uint64_t need) {
    // First the staging directories that no process holds, which take disk
    // space but don't count toward the limit (CACHE-001).
    (void)ReclaimStages();
    enum class Kind { artifact, includes, root, kept };
    struct Entry {
        std::string fp;     // or a root's name, or the file of a compile's include records
        std::int64_t used;  // ns since the epoch; the least for none
        std::uint64_t size;
        Kind kind = Kind::artifact;
    };
    std::vector<Entry> all;
    const std::string artifacts = join(dir_, "artifacts");
    auto [prefixes, err] = os::ReadDir(artifacts);
    for (const auto& pre : prefixes) {
        const std::string predir = join(artifacts, pre->Name());
        auto [names, err2] = os::ReadDir(predir);
        for (const auto& it : names) {
            std::string fp = it->Name().str();
            const std::string at = join(predir, fp);
            std::int64_t used = std::numeric_limits<std::int64_t>::min();
            if (auto [fi, uerr] = os::Stat(join(at, usedName)); !uerr) used = fi->ModTime().UnixNano();
            all.push_back(Entry{fp, used, regularBytes(at)});
        }
    }
    // The roots of images (SANDBOX-008), by their last use, as artifacts.
    const std::string roots = join(dir_, "roots");
    auto [names, rerr] = os::ReadDir(roots);
    for (const auto& it : names) {
        const std::string at = join(roots, it->Name());
        std::int64_t used = std::numeric_limits<std::int64_t>::min();
        if (auto [fi, uerr] = os::Stat(join(at, usedName)); !uerr) used = fi->ModTime().UnixNano();
        all.push_back(Entry{it->Name().str(), used, regularBytes(at), Kind::root});
    }
    // The include records of each compile's base fingerprint (IDENT-002),
    // by their last use: their file is rewritten whenever a record is added
    // or matched.
    const std::string includes = join(dir_, "includes");
    auto [ipres, ierr] = os::ReadDir(includes);
    for (const auto& pre : ipres) {
        const std::string predir = join(includes, pre->Name());
        auto [files, ferr] = os::ReadDir(predir);
        for (const auto& it : files) {
            const std::string base = it->Name().str();
            if (!validFingerprint(base)) continue;  // a lock, or a rewrite in progress
            auto [fi, serr] = os::Lstat(join(predir, base));
            if (serr || !fi->Mode().IsRegular()) continue;
            all.push_back(Entry{join(predir, base), fi->ModTime().UnixNano(), static_cast<std::uint64_t>(fi->Size()), Kind::includes});
        }
    }
    // The files of kept evaluations (ENGINE-020 rule 8), by their last
    // use: one that is read is touched. A kept evaluation that lost a file
    // is evaluated again.
    (void)filepath::WalkDir(join(dir_, "kept"), [&](std::string_view path, const ptr<fs::DirEntry>& d, gopp::error werr) -> gopp::error {
        if (werr) return nullptr;
        if (!d->Type().IsRegular()) return nullptr;
        if (auto [fi, ierr] = d->Info(); !ierr) all.push_back(Entry{std::string(path), fi->ModTime().UnixNano(), static_cast<std::uint64_t>(fi->Size()), Kind::kept});
        return nullptr;
    });
    std::sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.used < b.used; });
    std::uint64_t freed = 0;
    for (const auto& e : all) {
        if (freed >= need) break;
        if (e.kind == Kind::root) {
            // Never while a job uses it, as a held artifact.
            if (auto n = removeRoot(e.fp)) freed += *n;
            continue;
        }
        if (e.kind == Kind::kept) {
            if (!os::Remove(e.fp)) freed += e.size;
            continue;
        }
        if (e.kind == Kind::includes) {
            // Its lock file stays, as RemoveIncludeRecords leaves it: another
            // build may hold it.
            if (!os::Remove(e.fp)) freed += e.size;
            continue;
        }
        if (held(e.fp)) continue;  // never evicted while held; the cache stays over its limit instead
        (void)os::RemoveAll(artifactDir(e.fp));
        freed += e.size;
    }
    return freed;
}

void LocalCache::EvictToLimit() { makeRoom(0); }

void LocalCache::CountKept(std::uint64_t written) {
    if (written == 0) return;
    adjustSize(static_cast<std::int64_t>(written));
    makeRoom(0);
}

}  // namespace jolt::cache
