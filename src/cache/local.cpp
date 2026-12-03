#include "cache/local.hpp"

#include "cache/links.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <sstream>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

namespace jolt::cache {

namespace fs = std::filesystem;

std::string DefaultDirectory() {
#if defined(__APPLE__)
    const char* home = std::getenv("HOME");
    return fs::path(home ? home : ".") / "Library/Caches/jolt";
#elif defined(_WIN32)
    const char* local = std::getenv("LOCALAPPDATA");
    return fs::path(local ? local : ".") / "jolt";
#else
    if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x) return fs::path(x) / "jolt";
    const char* home = std::getenv("HOME");
    return fs::path(home ? home : ".") / ".cache/jolt";
#endif
}

std::uint64_t LimitFor(std::uint64_t total) { return std::min(total / 10, std::uint64_t(100) << 30); }

bool IsEmptyDirectory(const std::string& p) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(p, ec)) || ec) return false;
    return fs::directory_iterator(p, ec) == fs::directory_iterator() && !ec;
}

namespace {

// Free bytes on the file system that holds p.
std::optional<std::uint64_t> freeBytes(const fs::path& p) {
    struct statvfs st;
    if (::statvfs(p.c_str(), &st) != 0) return std::nullopt;
    return static_cast<std::uint64_t>(st.f_bavail) * st.f_frsize;
}

}  // namespace

std::uint64_t DefaultLimit(const std::string& dir) {
    struct statvfs st;
    fs::path p = dir;
    std::error_code ec;
    while (!fs::exists(p, ec) && p.has_parent_path() && p != p.parent_path()) p = p.parent_path();
    if (::statvfs(p.c_str(), &st) != 0) return std::uint64_t(100) << 30;
    return LimitFor(static_cast<std::uint64_t>(st.f_blocks) * st.f_frsize);
}

namespace {

constexpr const char* manifestName = "manifest";
constexpr const char* outputName = "output";
constexpr const char* usedName = "used";

std::string randomSuffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

bool processAlive(long pid) { return pid > 0 && (::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM); }

std::optional<std::string> readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool validFingerprint(const std::string& fp) {
    return fp.size() == 64 && fp.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// What a file's record holds (CACHE-001): its inode number, size,
// modification time and change time, in nanoseconds, when its content last
// matched its hash. Any write changes the times; replacing it, the inode.
using Stamp = FileStamp;

std::optional<Stamp> stampOf(const fs::path& p) {
    struct ::stat st;
    if (::lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
    Stamp s;
    s.ino = static_cast<std::uint64_t>(st.st_ino);
    s.size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
    s.mtime = std::int64_t(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
    s.ctime = std::int64_t(st.st_ctimespec.tv_sec) * 1000000000 + st.st_ctimespec.tv_nsec;
#else
    s.mtime = std::int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    s.ctime = std::int64_t(st.st_ctim.tv_sec) * 1000000000 + st.st_ctim.tv_nsec;
#endif
    return s;
}

// A file whose times are this close to now may still be written within the
// same tick of the file system's clock without its times changing, so its
// record isn't kept and it is hashed again next time (as git's racy index).
// Files the cache stores itself are exempt: nothing else writes them then.
constexpr std::int64_t racyNs = 100'000'000;

bool racy(const Stamp& s) {
    struct timespec now;
    ::clock_gettime(CLOCK_REALTIME, &now);
    std::int64_t n = std::int64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
    return n - std::max(s.mtime, s.ctime) < racyNs;
}

constexpr const char* checkedName = "checked";

// The records of an artifact's files: "<ino> <size> <mtime> <ctime> <path>".
std::map<std::string, Stamp> readStamps(const fs::path& file) {
    std::map<std::string, Stamp> out;
    std::ifstream in(file, std::ios::binary);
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
void writeStamps(const fs::path& file, const std::map<std::string, Stamp>& stamps) {
    std::string text;
    for (const auto& [path, s] : stamps) text += std::format("{} {} {} {} {}\n", s.ino, s.size, s.mtime, s.ctime, path);
    fs::path tmp = file.string() + "." + std::to_string(::getpid()) + "." + randomSuffix();
    std::error_code ec;
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out) {
            fs::remove(tmp, ec);
            return;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) fs::remove(tmp, ec);
}

}  // namespace

std::variant<std::unique_ptr<LocalCache>, std::string> LocalCache::Open(const std::string& dir, std::optional<std::uint64_t> limit) {
    std::error_code ec;
    fs::create_directories(fs::path(dir) / "artifacts", ec);
    if (ec) return std::format("{}: can't create the local cache: {}", dir, ec.message());
    fs::create_directories(fs::path(dir) / "tmp", ec);
    fs::create_directories(fs::path(dir) / "holds", ec);
    // Readable and writable only by its owner (CACHE-001).
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    if (ec) return std::format("{}: can't restrict the local cache to its owner: {}", dir, ec.message());

    // Partial data of processes that died while storing (tmp/<pid>-<random>).
    for (fs::directory_iterator it(fs::path(dir) / "tmp", ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = it->path().filename().string();
        long pid = std::strtol(name.c_str(), nullptr, 10);
        if (!processAlive(pid)) {
            std::error_code rec;
            fs::remove_all(it->path(), rec);
        }
    }
    return std::unique_ptr<LocalCache>(new LocalCache(dir, limit ? *limit : DefaultLimit(dir)));
}

std::string LocalCache::artifactDir(const std::string& fp) const { return fs::path(dir_) / "artifacts" / fp.substr(0, 2) / fp; }

void LocalCache::touch(const std::string& fp) {
    std::ofstream(fs::path(artifactDir(fp)) / usedName, std::ios::trunc) << "";
    std::error_code ec;
    fs::last_write_time(fs::path(artifactDir(fp)) / usedName, fs::file_time_type::clock::now(), ec);
}

bool LocalCache::Has(const std::string& fp) {
    if (!validFingerprint(fp)) return false;
    std::error_code ec;
    if (!fs::is_regular_file(fs::path(artifactDir(fp)) / manifestName, ec)) return false;
    touch(fp);
    return true;
}

bool LocalCache::Contains(const std::string& fp) const {
    std::error_code ec;
    return validFingerprint(fp) && fs::is_regular_file(fs::path(artifactDir(fp)) / manifestName, ec);
}

std::optional<std::string> LocalCache::Store(const std::string& fp, const std::string& src, const std::vector<std::string>& files,
                                             const std::string& output, const std::map<std::string, std::string>& links) {
    if (!validFingerprint(fp)) return std::format("not a fingerprint: {}", fp);
    std::error_code ec;
    if (fs::is_regular_file(fs::path(artifactDir(fp)) / manifestName, ec)) {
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
        fs::file_status st = fs::symlink_status(fs::path(src) / f, ec);
        if (auto l = links.find(f); l != links.end()) {
            e.link_target = l->second;
        } else if (!ec && fs::is_symlink(st)) {
            e.link_target = fs::read_symlink(fs::path(src) / f, ec).generic_string();
            if (ec) return std::format("{}: can't read the symbolic link: {}", f, ec.message());
            if (e.link_target.empty()) return std::format("the symbolic link \"{}\" has an empty target", f);
        } else if (!ec && fs::is_directory(st)) {
            e.directory = true;
        } else {
            bytes += fs::file_size(fs::path(src) / f, ec);
            if (ec) return std::format("{}: the output is missing: {}", f, ec.message());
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
    if (Size() + bytes > limit_) evict(Size() + bytes - limit_);
    if (auto free = freeBytes(dir_); free && *free < bytes) {
        evict(bytes - *free);
        if (auto again = freeBytes(dir_); again && *again < bytes) {
            return std::format("{}: the local cache is out of space: {} bytes needed, {} free", dir_, bytes, *again);
        }
    }

    fs::path tmp = fs::path(dir_) / "tmp" / std::format("{}-{}", ::getpid(), randomSuffix());
    auto cleanup = [&] {
        std::error_code rec;
        fs::remove_all(tmp, rec);
    };
    fs::create_directories(tmp / "files", ec);
    if (ec) return std::format("{}: can't store in the local cache: {}", dir_, ec.message());
    std::string manifest;
    // Each file's record, checked as it is stored (CACHE-001): nothing else
    // writes to tmp.
    std::map<std::string, Stamp> stamps;
    for (const auto& entry : entries) {
        const std::string& f = entry.path;
        fs::path to = tmp / "files" / f;
        fs::create_directories(to.parent_path(), ec);
        if (entry.IsLink()) {
            // As a link in the cache too, where links can be made: "l
            // <target length> <target> <path>".
            if (!LinksUnavailable()) fs::create_symlink(entry.link_target, to, ec);
            if (ec) {
                cleanup();
                return std::format("{}: can't store the symbolic link {}: {}", dir_, f, ec.message());
            }
            manifest += std::format("l {} {} {}\n", entry.link_target.size(), entry.link_target, f);
            continue;
        }
        if (entry.IsDirectory()) {
            // An empty directory (CACHE-005): "d <path>".
            fs::create_directories(to, ec);
            if (ec) {
                cleanup();
                return std::format("{}: can't store the empty directory {}: {}", dir_, f, ec.message());
            }
            manifest += std::format("d {}\n", f);
            continue;
        }
        fs::copy_file(fs::path(src) / f, to, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            cleanup();
            return std::format("{}: the local cache is out of space or can't be written ({} bytes needed): {}", dir_, bytes,
                               ec.message());
        }
        auto before = stampOf(to);
        auto h = ident::HashFile(to);
        if (!h) {
            cleanup();
            return std::format("{}: can't read the stored file", to.string());
        }
        if (auto after = stampOf(to); before && after && *before == *after) stamps[f] = *after;
        bool exec = (fs::status(to, ec).permissions() & fs::perms::owner_exec) != fs::perms::none;
        manifest += std::format("{} {} {} {}\n", exec ? 1 : 0, fs::file_size(to, ec), ident::Hex(*h), f);
    }
    {
        std::ofstream(tmp / outputName, std::ios::binary) << output;
        writeStamps(tmp / checkedName, stamps);
        std::ofstream m(tmp / manifestName, std::ios::binary);
        m << manifest;
        if (!m) {
            cleanup();
            return std::format("{}: the local cache is out of space ({} bytes needed)", dir_, bytes);
        }
    }
    // Visible only once complete: one rename. If another build stored the
    // same fingerprint meanwhile, its copy is kept.
    fs::create_directories(fs::path(artifactDir(fp)).parent_path(), ec);
    fs::rename(tmp, artifactDir(fp), ec);
    if (ec) cleanup();
    touch(fp);
    return std::nullopt;
}

std::variant<Artifact, std::string> LocalCache::Read(const std::string& fp) {
    auto r = manifest(fp);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    Artifact a;
    a.files = *std::get<std::shared_ptr<const Manifest>>(r);
    a.output = readAll(fs::path(artifactDir(fp)) / outputName).value_or("");
    touch(fp);
    return a;
}

std::variant<std::shared_ptr<const LocalCache::Manifest>, std::string> LocalCache::manifest(const std::string& fp) {
    // A manifest never changes once stored (CACHE-INV-003): parsed once
    // per process, while the artifact is there.
    std::error_code ec;
    if (!fs::is_regular_file(fs::path(artifactDir(fp)) / manifestName, ec)) return std::format("{}: not in the local cache", fp);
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
    auto m = readAll(fs::path(artifactDir(fp)) / manifestName);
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

// Puts the cache's file from at to: a hard link if place asks for one and
// one can be made, else a copy.
void placeFile(const fs::path& from, const fs::path& to, LocalCache::Place place, std::error_code& ec) {
    if (place == LocalCache::Place::link) {
        fs::remove(to, ec);
        fs::create_hard_link(from, to, ec);
        if (!ec) return;
    }
    ec.clear();
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
}

}  // namespace

std::optional<std::string> LocalCache::placeEntry(const std::string& fp, const Artifact& a, const FileEntry& f, const std::string& to, Place place) {
    fs::path from = fs::path(artifactDir(fp)) / "files" / f.path;
    std::error_code ec;
    if (f.IsDirectory()) {
        // Created, empty (CACHE-005).
        if (!fs::is_directory(fs::symlink_status(from, ec))) {
            fs::remove_all(artifactDir(fp), ec);
            return std::format("the artifact {} in the local cache is corrupt ({} isn't the empty directory its manifest lists); it was removed", fp,
                               f.path);
        }
        fs::create_directories(to, ec);
        if (ec) return std::format("{}: {}", to, ec.message());
        return std::nullopt;
    }
    if (f.IsLink()) {
        // Recreated as a link with the same target (CACHE-004); where links
        // can't be made, which the cache then holds only in its manifest, a
        // copy of what it names.
        if (LinksUnavailable()) {
            const fs::path files = fs::path(artifactDir(fp)) / "files";
            return PlaceLinkCopy(a.files, f.path, to, [&](const FileEntry& e) { return files / e.path; });
        }
        fs::path stored = fs::read_symlink(from, ec);
        if (ec || stored.generic_string() != f.link_target) {
            fs::remove_all(artifactDir(fp), ec);
            return std::format("the artifact {} in the local cache is corrupt ({} isn't the symbolic link its manifest lists); it was removed", fp, f.path);
        }
        fs::create_directories(fs::path(to).parent_path(), ec);
        if (auto lec = PlaceLink(f.link_target, to)) return std::format("{}: {}", to, lec.message());
        return std::nullopt;
    }
    fs::create_directories(fs::path(to).parent_path(), ec);
    placeFile(from, to, place, ec);
    if (ec) return std::format("{}: {}", to, ec.message());
    return std::nullopt;
}

std::string LocalCache::FilesDir(const std::string& fp) const { return fs::path(artifactDir(fp)) / "files"; }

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
    const fs::path files = fs::path(artifactDir(fp)) / "files";
    const fs::path record = fs::path(artifactDir(fp)) / checkedName;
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
        const fs::path from = files / f.path;
        auto now = stampOf(from);
        const auto& stamps = changed ? *changed : *known;
        if (now) {
            if (auto it = stamps.find(f.path); it != stamps.end() && it->second == *now) continue;
        }
        // Changed since its record, or never recorded: its content is
        // checked (CACHE-001).
        auto h = now ? ident::HashFile(from) : std::nullopt;
        if (now) hashed_ += now->size;
        if (!h || *h != f.hash) {
            // Corrupt: removed, so that a later build rebuilds it.
            std::error_code ec;
            fs::remove_all(artifactDir(fp), ec);
            return std::format("the artifact {} in the local cache is corrupt ({} doesn't match its hash); it was removed", fp, f.path);
        }
        if (!changed) changed = *known;
        auto after = stampOf(from);
        if (after && *after == *now && !racy(*after)) {
            (*changed)[f.path] = *after;
        } else {
            changed->erase(f.path);
        }
    }
    if (changed) {
        writeStamps(record, *changed);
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
    auto r = Read(fp);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    const Artifact& a = std::get<Artifact>(r);
    if (auto e = checkFiles(fp, a.files, [](const FileEntry&) { return true; })) return e;
    for (const auto& f : a.files) {
        if (auto e = placeEntry(fp, a, f, fs::path(dest) / f.path, place)) return e;
    }
    return std::nullopt;
}

std::optional<std::string> LocalCache::ExtractFile(const std::string& fp, const std::string& path, const std::string& dest, Place place) {
    auto r = Read(fp);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    const Artifact& a = std::get<Artifact>(r);
    // Its files are checked first; where links can't be made, all of them,
    // as a link's copy may name any (CACHE-004).
    if (auto e = checkFiles(fp, a.files, [&](const FileEntry& f) { return LinksUnavailable() || within(f, path) || within(f, path + "/"); })) return e;
    if (path.ends_with("/")) {
        std::error_code ec;
        fs::create_directories(dest, ec);
        for (const auto& f : a.files) {
            if (!f.path.starts_with(path)) continue;
            if (auto e = placeEntry(fp, a, f, fs::path(dest) / f.path.substr(path.size()), place)) return e;
        }
        return std::nullopt;
    }
    for (const auto& f : a.files) {
        if (f.path == path) return placeEntry(fp, a, f, dest, place);
    }
    // A directory inside a directory output, named without its trailing
    // "/", as the path operator gives it: install/ / "include/eigen3"
    // (DSL-002).
    if (!path.empty() && std::any_of(a.files.begin(), a.files.end(), [&](const auto& f) { return f.path.starts_with(path + "/"); })) {
        return ExtractFile(fp, path + "/", dest, place);
    }
    return std::format("the artifact {} has no file {}", fp, path);
}

namespace {

// One record per block: a line "<hash> <path>" per header, then "--".
std::vector<LocalCache::IncludeRecord> parseRecords(std::istream& in) {
    std::vector<LocalCache::IncludeRecord> out;
    LocalCache::IncludeRecord cur;
    std::string line;
    while (std::getline(in, line)) {
        if (line == "--") {
            out.push_back(std::move(cur));
            cur.clear();
            continue;
        }
        if (line.size() < 66 || line[64] != ' ') continue;
        ident::ReadHeader h;
        bool ok = true;
        for (std::size_t k = 0; k < 32 && ok; ++k) {
            auto hex = [&](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
            int hi = hex(line[2 * k]), lo = hex(line[2 * k + 1]);
            if (hi < 0 || lo < 0) ok = false;
            else h.hash[k] = static_cast<std::uint8_t>(hi * 16 + lo);
        }
        if (!ok) continue;
        h.path = line.substr(65);
        cur.push_back(std::move(h));
    }
    return out;
}

}  // namespace

std::vector<LocalCache::IncludeRecord> LocalCache::IncludeRecords(const std::string& base) {
    std::ifstream in(fs::path(dir_) / "includes" / base.substr(0, 2) / base);
    return parseRecords(in);
}

// Rewrites the records of base with f, atomically, holding a lock on the
// records file so that concurrent builds don't lose each other's records.
static void updateRecords(const fs::path& file, const std::function<void(std::vector<LocalCache::IncludeRecord>&)>& f) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    int lock = ::open((file.string() + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock >= 0) ::flock(lock, LOCK_EX);
    std::vector<LocalCache::IncludeRecord> records;
    {
        std::ifstream in(file);
        records = parseRecords(in);
    }
    f(records);
    fs::path tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        for (const auto& r : records) {
            for (const auto& h : r) out << ident::Hex(h.hash) << ' ' << h.path << '\n';
            out << "--\n";
        }
    }
    fs::rename(tmp, file, ec);
    if (lock >= 0) ::close(lock);
}

void LocalCache::AddIncludeRecord(const std::string& base, IncludeRecord record) {
    updateRecords(fs::path(dir_) / "includes" / base.substr(0, 2) / base, [&](std::vector<IncludeRecord>& rs) {
        std::erase(rs, record);
        rs.insert(rs.begin(), std::move(record));
        if (rs.size() > MaxIncludeRecords) rs.resize(MaxIncludeRecords);
    });
}

void LocalCache::MatchedIncludeRecord(const std::string& base, const IncludeRecord& record) {
    updateRecords(fs::path(dir_) / "includes" / base.substr(0, 2) / base, [&](std::vector<IncludeRecord>& rs) {
        auto it = std::find(rs.begin(), rs.end(), record);
        if (it == rs.end() || it == rs.begin()) return;
        IncludeRecord r = std::move(*it);
        rs.erase(it);
        rs.insert(rs.begin(), std::move(r));
    });
}

void LocalCache::Hold(const std::string& fp, const std::string& build) {
    std::error_code ec;
    fs::create_directories(fs::path(dir_) / "holds" / fp, ec);
    std::ofstream(fs::path(dir_) / "holds" / fp / build, std::ios::trunc) << "";
}

void LocalCache::Release(const std::string& fp, const std::string& build) {
    std::error_code ec;
    fs::remove(fs::path(dir_) / "holds" / fp / build, ec);
    fs::remove(fs::path(dir_) / "holds" / fp, ec);  // only if empty
}

bool LocalCache::held(const std::string& fp) const {
    std::error_code ec;
    auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(fs::path(dir_) / "holds" / fp, ec), end; !ec && it != end; it.increment(ec)) {
        auto t = fs::last_write_time(it->path(), ec);
        if (!ec && now - t < HoldExpiry) return true;
    }
    return false;
}

std::optional<std::uint64_t> LocalCache::Remove(const std::string& fp) {
    if (!validFingerprint(fp)) return 0;
    if (held(fp)) return std::nullopt;
    std::uint64_t size = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(artifactDir(fp), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->symlink_status(ec).type() == fs::file_type::regular) size += it->file_size(ec);
    }
    fs::remove_all(artifactDir(fp), ec);
    return size;
}

void LocalCache::RemoveIncludeRecords(const std::string& base) {
    std::error_code ec;
    fs::remove(fs::path(dir_) / "includes" / base.substr(0, 2) / base, ec);
}

std::pair<std::uint64_t, std::vector<std::string>> LocalCache::RemoveAll() {
    std::uint64_t freed = 0;
    std::vector<std::string> kept;
    std::error_code ec;
    std::vector<std::string> fps;
    for (fs::directory_iterator a(fs::path(dir_) / "artifacts", ec), end; !ec && a != end; a.increment(ec)) {
        std::error_code ec2;
        for (fs::directory_iterator b(a->path(), ec2), e2; !ec2 && b != e2; b.increment(ec2)) fps.push_back(b->path().filename().string());
    }
    for (const auto& fp : fps) {
        if (auto n = Remove(fp)) freed += *n;
        else kept.push_back(fp);
    }
    fs::remove_all(fs::path(dir_) / "includes", ec);
    return {freed, kept};
}

std::uint64_t LocalCache::Size() {
    std::uint64_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(fs::path(dir_) / "artifacts", ec), end; !ec && it != end; it.increment(ec)) {
        if (it->symlink_status(ec).type() == fs::file_type::regular) total += it->file_size(ec);
    }
    return total;
}

void LocalCache::evict(std::uint64_t need) {
    struct Entry {
        std::string fp;
        fs::file_time_type used;
        std::uint64_t size;
    };
    std::vector<Entry> all;
    std::error_code ec;
    for (fs::directory_iterator pre(fs::path(dir_) / "artifacts", ec), end; !ec && pre != end; pre.increment(ec)) {
        for (fs::directory_iterator it(pre->path(), ec); !ec && it != end; it.increment(ec)) {
            std::string fp = it->path().filename().string();
            std::uint64_t size = 0;
            for (fs::recursive_directory_iterator f(it->path(), ec), fe; !ec && f != fe; f.increment(ec)) {
                if (f->symlink_status(ec).type() == fs::file_type::regular) size += f->file_size(ec);
            }
            auto used = fs::last_write_time(it->path() / usedName, ec);
            if (ec) {
                used = fs::file_time_type::min();
                ec.clear();
            }
            all.push_back(Entry{fp, used, size});
        }
    }
    std::sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.used < b.used; });
    std::uint64_t freed = 0;
    for (const auto& e : all) {
        if (freed >= need) break;
        if (held(e.fp)) continue;  // never evicted while held; the cache stays over its limit instead
        fs::remove_all(artifactDir(e.fp), ec);
        freed += e.size;
    }
}

void LocalCache::EvictToLimit() {
    std::uint64_t size = Size();
    if (size > limit_) evict(size - limit_);
}

}  // namespace jolt::cache
