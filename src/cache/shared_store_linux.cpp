// The shared cache's store (CACHE-002), which runs on Linux only (the
// product's scope): Windows's builds leave this file out and have
// shared_store_windows.cpp instead (docs/windows-port.md).
#include "cache/shared_store.hpp"

#include "cache/links.hpp"
#include "files/sys.hpp"
#include "ident/nix.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <format>
#include <functional>
#include <mutex>
#include <queue>
#include <sstream>
#include <system_error>
#include <tuple>

namespace jolt::cache {

namespace os = gopp::os;
namespace filepath = gopp::filepath;
namespace syscall = gopp::syscall;
using Time = std::chrono::system_clock::time_point;

namespace {

// The errno of a system call's error, EIO for any other error.
int codeOf(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<syscall::Errno>(err)) return e->Code;
    return EIO;
}

std::string join(std::string_view a, std::string_view b) { return filepath::Join(a, b).str(); }

}  // namespace

namespace {

StoreError invalid(std::string m) { return StoreError{ErrorCode::invalid_argument, std::move(m)}; }
StoreError precondition(std::string m) { return StoreError{ErrorCode::failed_precondition, std::move(m)}; }
StoreError notFound(std::string m) { return StoreError{ErrorCode::not_found, std::move(m)}; }
StoreError exhausted(std::string m) { return StoreError{ErrorCode::resource_exhausted, std::move(m)}; }
StoreError internal(std::string m) { return StoreError{ErrorCode::internal, std::move(m)}; }
// A failed write: out of space is RESOURCE_EXHAUSTED, anything else INTERNAL.
StoreError writeError(const std::string& p, int err) {
    std::string m = std::format("{}: can't write: {}", p, std::generic_category().message(err));
    return err == ENOSPC || err == EDQUOT ? exhausted(std::move(m)) : internal(std::move(m));
}

template <std::size_t N>
std::string hexOf(const std::array<std::uint8_t, N>& a) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(2 * N);
    for (auto b : a) {
        s.push_back(digits[b >> 4]);
        s.push_back(digits[b & 15]);
    }
    return s;
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> parseHex(std::string_view s) {
    if (s.size() != 2 * N) return std::nullopt;
    auto nibble = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    std::array<std::uint8_t, N> a{};
    for (std::size_t k = 0; k < N; ++k) {
        int hi = nibble(s[2 * k]), lo = nibble(s[2 * k + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        a[k] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return a;
}

std::int64_t toMs(Time t) { return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count(); }
Time fromMs(std::int64_t ms) { return Time(std::chrono::duration_cast<Time::duration>(std::chrono::milliseconds(ms))); }

Time mtimeOf(const os::FileInfo& fi) {
    return Time(std::chrono::duration_cast<Time::duration>(std::chrono::nanoseconds(fi.ModTime().UnixNano())));
}

// Writes all of data to fd; the error of the write that failed.
gopp::error writeAll(int fd, std::string_view data) {
    while (!data.empty()) {
        auto [n, err] = syscall::Write(fd, gopp::as_bytes(data));
        if (err == syscall::EINTR_) continue;
        if (err) return err;
        if (n <= 0) return syscall::errnoError(EIO);
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return nullptr;
}

// Reads n bytes at offset; false on an error or a short file.
bool preadAll(int fd, char* buf, std::size_t n, std::uint64_t offset) {
    while (n > 0) {
        auto [r, err] = syscall::Pread(fd, std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(buf), n), static_cast<gopp::int64>(offset));
        if (err == syscall::EINTR_) continue;
        if (err || r <= 0) return false;
        buf += r;
        n -= static_cast<std::size_t>(r);
        offset += static_cast<std::uint64_t>(r);
    }
    return true;
}

// Whether fd's file is longer than size: a byte at that offset.
bool longerThan(int fd, std::uint64_t size) {
    char extra;
    for (;;) {
        auto [r, err] = syscall::Pread(fd, std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(&extra), 1), static_cast<gopp::int64>(size));
        if (err == syscall::EINTR_) continue;
        return err || r != 0;
    }
}

// Creates the new file p (O_EXCL) with mode perm and writes content to it:
// 0, or the errno of what failed, with the file removed.
int createFile(const std::string& p, std::string_view content, gopp::uint32 perm) {
    auto [fd, err] = syscall::Open(p, syscall::O_WRONLY_ | syscall::O_CREAT_ | syscall::O_EXCL_ | syscall::O_CLOEXEC_, perm);
    if (err) return codeOf(err);
    if (auto werr = writeAll(fd, content)) {
        (void)syscall::Close(fd);
        (void)os::Remove(p);
        return codeOf(werr);
    }
    (void)syscall::Close(fd);
    return 0;
}

// Opens the file p to read: its descriptor, or -1.
int openRead(const std::string& p) {
    auto [fd, err] = syscall::Open(p, syscall::O_RDONLY_ | syscall::O_CLOEXEC_, 0);
    return err ? -1 : fd;
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = os::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

// A parser of the store's own text formats.
struct Parser {
    std::string_view s;
    bool ok = true;

    void expect(std::string_view lit) {
        if (!s.starts_with(lit)) ok = false;
        else s.remove_prefix(lit.size());
    }
    // Up to the next space or line break, which it consumes.
    std::string_view word() {
        auto end = s.find_first_of(" \n");
        if (end == std::string_view::npos) {
            ok = false;
            return {};
        }
        std::string_view w = s.substr(0, end);
        s.remove_prefix(end + 1);
        return w;
    }
    std::uint64_t number() {
        std::string_view w = word();
        if (w.empty() || w.size() > 20 || w.find_first_not_of("0123456789") != std::string_view::npos) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (char c : w) v = v * 10 + static_cast<std::uint64_t>(c - '0');
        return v;
    }
    Digest digest() {
        auto d = parseHex<32>(word());
        if (!d) ok = false;
        return d.value_or(Digest{});
    }
    // n bytes followed by a line break.
    std::string bytes(std::uint64_t n) {
        if (s.size() < n + 1 || s[n] != '\n') {
            ok = false;
            return {};
        }
        std::string out(s.substr(0, n));
        s.remove_prefix(n + 1);
        return out;
    }
};

// Appends the checksum line that the store checks when it reads the file back.
std::string withCheck(std::string body) {
    body += std::format("check {}\n", ident::Hex(ident::HashBytes(body)));
    return body;
}
// The body of a file with a valid checksum line, or nothing.
std::optional<std::string_view> checked(std::string_view data) {
    auto pos = data.rfind("check ");
    if (pos == std::string_view::npos || (pos > 0 && data[pos - 1] != '\n')) return std::nullopt;
    std::string_view body = data.substr(0, pos);
    std::string_view line = data.substr(pos);
    if (line != std::format("check {}\n", ident::Hex(ident::HashBytes(body)))) return std::nullopt;
    return body;
}

std::string encodeManifest(const SharedArtifact& a) {
    std::string s = "JART1\n";
    s += std::format("root {}\n", ident::Hex(a.root));
    if (a.output) s += std::format("output {} {}\n", ident::Hex(a.output->digest), a.output->size);
    else s += "output -\n";
    s += std::format("files {}\n", a.files.size());
    for (const auto& f : a.files) {
        // A symbolic link (CACHE-004): "l <path length> <path>", then
        // "<target length> <target>".
        // An empty directory (CACHE-005): "d <path length> <path>".
        if (f.IsLink()) s += std::format("l {} {}\n{} {}\n", f.path.size(), f.path, f.link_target.size(), f.link_target);
        else if (f.IsDirectory()) s += std::format("d {} {}\n", f.path.size(), f.path);
        else s += std::format("f {} {} {} {} {}\n", f.executable ? 1 : 0, f.size, ident::Hex(f.hash), f.path.size(), f.path);
    }
    return withCheck(std::move(s));
}

std::optional<SharedArtifact> decodeManifest(const Digest& fp, std::string_view data) {
    auto body = checked(data);
    if (!body) return std::nullopt;
    Parser p{*body};
    SharedArtifact a;
    a.fingerprint = fp;
    p.expect("JART1\nroot ");
    a.root = p.digest();
    p.expect("output ");
    if (p.s.starts_with("-\n")) p.expect("-\n");
    else {
        OutputRef o;
        o.digest = p.digest();
        o.size = p.number();
        a.output = o;
    }
    p.expect("files ");
    std::uint64_t n = p.number();
    for (std::uint64_t k = 0; p.ok && k < n; ++k) {
        FileEntry f;
        if (p.s.starts_with("l ")) {
            p.expect("l ");
            f.path = p.bytes(p.number());
            f.link_target = p.bytes(p.number());
            if (f.link_target.empty()) p.ok = false;
            a.files.push_back(std::move(f));
            continue;
        }
        if (p.s.starts_with("d ")) {
            p.expect("d ");
            f.path = p.bytes(p.number());
            f.directory = true;
            a.files.push_back(std::move(f));
            continue;
        }
        p.expect("f ");
        f.executable = p.number() != 0;
        f.size = p.number();
        f.hash = p.digest();
        f.path = p.bytes(p.number());
        a.files.push_back(std::move(f));
    }
    if (!p.ok || !p.s.empty()) return std::nullopt;
    return a;
}

std::string encodeIncludes(const std::vector<SharedIncludeRecord>& records) {
    std::string s = std::format("JINC1\nrecords {}\n", records.size());
    for (const auto& r : records) {
        s += std::format("r {}\n", r.headers.size());
        for (const auto& h : r.headers) s += std::format("h {} {} {}\n", ident::Hex(h.hash), h.path.size(), h.path);
    }
    return withCheck(std::move(s));
}

std::optional<std::vector<SharedIncludeRecord>> decodeIncludes(std::string_view data) {
    auto body = checked(data);
    if (!body) return std::nullopt;
    Parser p{*body};
    p.expect("JINC1\nrecords ");
    std::uint64_t n = p.number();
    std::vector<SharedIncludeRecord> out;
    for (std::uint64_t k = 0; p.ok && k < n; ++k) {
        SharedIncludeRecord r;
        p.expect("r ");
        std::uint64_t nh = p.number();
        for (std::uint64_t j = 0; p.ok && j < nh; ++j) {
            ident::ReadHeader h;
            p.expect("h ");
            h.hash = p.digest();
            h.path = p.bytes(p.number());
            r.headers.push_back(std::move(h));
        }
        r.id = IncludeRecordId(r.headers);
        out.push_back(std::move(r));
    }
    if (!p.ok || !p.s.empty()) return std::nullopt;
    return out;
}

// A Nix store path's record (DIST-005).
std::string encodeNixPath(const NixPathRecord& r) {
    std::string s = std::format("JNIX1\nname {} {}\nnar {} {}\nhash {} {}\nreferences {}\n", r.name.size(), r.name, ident::Hex(r.nar_object),
                                r.nar_size, r.nar_hash.size(), r.nar_hash, r.references.size());
    for (const auto& ref : r.references) s += std::format("{} {}\n", ref.size(), ref);
    return withCheck(std::move(s));
}

std::optional<NixPathRecord> decodeNixPath(std::string_view data) {
    auto body = checked(data);
    if (!body) return std::nullopt;
    Parser p{*body};
    NixPathRecord r;
    p.expect("JNIX1\nname ");
    r.name = p.bytes(p.number());
    p.expect("nar ");
    r.nar_object = p.digest();
    r.nar_size = p.number();
    p.expect("hash ");
    r.nar_hash = p.bytes(p.number());
    p.expect("references ");
    std::uint64_t n = p.number();
    for (std::uint64_t k = 0; p.ok && k < n; ++k) r.references.push_back(p.bytes(p.number()));
    if (!p.ok || !p.s.empty()) return std::nullopt;
    return r;
}

// A path of an artifact's file is relative, "/"-separated and normalized
// (contracts/cache.proto, PutArtifactRequest).
bool validPath(std::string_view path) {
    if (path.empty() || path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos) return false;
    for (;;) {
        auto slash = path.find('/');
        std::string_view part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string_view::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

std::atomic<std::uint64_t> tmpCounter{0};

}  // namespace

// ------------------------------------------------------------ ObjectWriter

ObjectWriter::ObjectWriter(SharedStore& store, BuildId build, Digest digest, std::uint64_t size, bool present, int fd, std::string tmp)
    : store_(store), build_(build), digest_(digest), size_(size), present_(present), fd_(fd), tmp_(std::move(tmp)),
      hasher_(std::make_unique<ident::Hasher>()) {}

ObjectWriter::~ObjectWriter() { abort(); }

void ObjectWriter::abort() {
    if (fd_ >= 0) {
        (void)syscall::Close(fd_);
        fd_ = -1;
    }
    if (!tmp_.empty()) {
        (void)os::Remove(tmp_);
        tmp_.clear();
    }
    done_ = true;
}

Status ObjectWriter::Write(std::string_view chunk) {
    if (present_) return std::nullopt;
    if (done_) return invalid("the write of the object has ended");
    if (chunk.size() > MaxChunk) {
        abort();
        return invalid(std::format("a chunk of {} bytes is over the limit of {}", chunk.size(), MaxChunk));
    }
    if (written_ + chunk.size() > size_) {
        abort();
        return invalid(std::format("the object {} is larger than its size, {} bytes", ident::Hex(digest_), size_));
    }
    if (auto werr = writeAll(fd_, chunk)) {
        std::string p = tmp_;
        abort();
        return writeError(p, codeOf(werr));
    }
    hasher_->Update(chunk);
    written_ += chunk.size();
    return std::nullopt;
}

Result<bool> ObjectWriter::Finish() {
    if (present_) return true;
    if (done_) return invalid("the write of the object has ended");
    if (written_ != size_) {
        abort();
        return invalid(std::format("the object {} has {} bytes, not its size, {}", ident::Hex(digest_), written_, size_));
    }
    if (hasher_->Final() != digest_) {
        abort();
        return invalid(std::format("the object {} doesn't match its digest", ident::Hex(digest_)));
    }
    (void)syscall::Fchmod(fd_, syscall::S_IRUSR_);
    (void)syscall::Close(fd_);
    fd_ = -1;
    Result<bool> r = false;
    {
        std::lock_guard lock(store_.mu_);
        r = store_.commitObject(&build_, digest_, ObjectKind::file, tmp_, size_, {});
    }
    if (std::holds_alternative<StoreError>(r)) abort();
    tmp_.clear();  // moved into place, or removed by commitObject
    done_ = true;
    return r;
}

// ------------------------------------------------------------ ObjectReader

ObjectReader::~ObjectReader() {
    if (fd_ >= 0) (void)syscall::Close(fd_);
}

Result<std::string> ObjectReader::Next(std::size_t max) {
    std::uint64_t n = std::min<std::uint64_t>(max, size_ - offset_);
    std::string out(static_cast<std::size_t>(n), '\0');
    if (n > 0 && !preadAll(fd_, out.data(), out.size(), offset_)) return internal("can't read the object");
    offset_ += n;
    return out;
}

// ------------------------------------------------------------ SharedStore

SharedStore::SharedStore(std::string dir, SharedStoreOptions options, int lock_fd)
    : dir_(std::move(dir)), options_(std::move(options)), lockFd_(lock_fd) {
    now_ = options_.now ? options_.now : [] { return std::chrono::system_clock::now(); };
    if (!options_.fs_size) options_.fs_size = [d = dir_] { return FileSystemSize(d); };
    std::optional<std::uint64_t> total;
    if (!options_.limit || !options_.min_free) total = options_.fs_size();
    limit_ = options_.limit ? *options_.limit : total ? SharedLimitFor(*total) : 0;
    minFree_ = options_.min_free ? *options_.min_free : total ? SharedMinFreeFor(*total) : 0;
    if (!options_.free_space) {
        options_.free_space = [d = dir_]() -> std::optional<std::uint64_t> {
            auto s = files::SpaceOf(d);
            if (!s) return std::nullopt;
            return s->avail;
        };
    }
}

SharedStore::~SharedStore() {
    if (lockFd_ >= 0) (void)syscall::Close(lockFd_);
}

Result<std::unique_ptr<SharedStore>> SharedStore::Open(const std::string& dir, SharedStoreOptions options) {
    auto fail = [&](std::string_view what, const gopp::error& err) {
        return internal(std::format("{}: {} the shared cache's storage directory: {}", dir, what, std::generic_category().message(codeOf(err))));
    };
    if (auto err = os::MkdirAll(dir, 0777)) return fail("can't create", err);
    // Readable and writable only by the user the server runs as (CACHE-003).
    if (auto err = os::Chmod(dir, 0700)) return fail("can't restrict to its owner", err);
    for (const char* sub : {"objects", "artifacts", "includes", "nix", "holds", "tmp"}) {
        if (auto err = os::MkdirAll(join(dir, sub), 0777)) return fail("can't write", err);
    }
    auto [lock, lerr] = syscall::Open(join(dir, "lock"), syscall::O_RDWR_ | syscall::O_CREAT_ | syscall::O_CLOEXEC_, 0600);
    if (lerr) return fail("can't write", lerr);
    // Without waiting: LOCK_NB_.
    if (syscall::Flock(lock, syscall::LOCK_EX_ | syscall::LOCK_NB_)) {
        (void)syscall::Close(lock);
        return internal(std::format("{}: another process uses the shared cache's storage directory", dir));
    }
    std::unique_ptr<SharedStore> s(new SharedStore(dir, std::move(options), lock));
    if (auto err = s->load()) return *err;
    return s;
}

std::string SharedStore::objectPath(const Digest& d, ObjectKind kind) const {
    std::string hex = ident::Hex(d);
    return filepath::Join(dir_, "objects", hex.substr(0, 2), kind == ObjectKind::tree ? hex + ".t" : hex).str();
}
std::string SharedStore::artifactPath(const Digest& fp) const {
    std::string hex = ident::Hex(fp);
    return filepath::Join(dir_, "artifacts", hex.substr(0, 2), hex).str();
}
std::string SharedStore::includePath(const Digest& base) const {
    std::string hex = ident::Hex(base);
    return filepath::Join(dir_, "includes", hex.substr(0, 2), hex).str();
}
Digest SharedStore::nixKey(std::string_view name) { return ident::HashBytes(name); }
std::string SharedStore::nixPath(const Digest& key) const {
    std::string hex = ident::Hex(key);
    return filepath::Join(dir_, "nix", hex.substr(0, 2), hex).str();
}
std::string SharedStore::holdsPath(const BuildId& b) const { return filepath::Join(dir_, "holds", hexOf(b)).str(); }
std::string SharedStore::tmpPath() const { return filepath::Join(dir_, "tmp", std::format("{}-{}", os::Getpid(), tmpCounter.fetch_add(1))).str(); }

std::uint64_t SharedStore::Size() const {
    std::lock_guard lock(mu_);
    return size_;
}

SharedStore::Children SharedStore::childrenOf(const dist::Tree& t) {
    Children out;
    for (const auto& e : t.entries) {
        switch (e.kind) {
            case dist::EntryKind::file:
            case dist::EntryKind::executable: out.emplace_back(e.digest, ObjectKind::file); break;
            case dist::EntryKind::directory: out.emplace_back(e.digest, ObjectKind::tree); break;
            case dist::EntryKind::symlink: break;
        }
    }
    return out;
}

// Loads the index from the storage directory, and removes what an earlier
// run left partial or incomplete.
Status SharedStore::load() {
    // The entries of the directories below dir_/sub: (path, name).
    auto below = [&](const char* sub) {
        std::vector<std::pair<std::string, std::string>> out;
        const std::string top = join(dir_, sub);
        auto [pres, err] = os::ReadDir(top);
        for (const auto& pre : pres) {
            const std::string at = join(top, pre->Name());
            auto [names, err2] = os::ReadDir(at);
            for (const auto& n : names) out.emplace_back(join(at, n->Name()), n->Name().str());
        }
        return out;
    };
    // Partial uploads: nothing in tmp/ is ever visible (CACHE-003).
    {
        const std::string tmp = join(dir_, "tmp");
        auto [entries, err] = os::ReadDir(tmp);
        for (const auto& e : entries) (void)os::RemoveAll(join(tmp, e->Name()));
        if (err) return internal(std::format("{}: can't read the shared cache's storage directory: {}", dir_, std::generic_category().message(codeOf(err))));
    }

    // Objects.
    struct Scanned {
        ObjectKind kind;
        std::uint64_t size;
        Time used;
        Children children;
    };
    std::map<Digest, Scanned> scanned;
    for (const auto& [path, name] : below("objects")) {
        ObjectKind kind = name.ends_with(".t") ? ObjectKind::tree : ObjectKind::file;
        auto d = parseHex<32>(kind == ObjectKind::tree ? std::string_view(name).substr(0, name.size() - 2) : std::string_view(name));
        auto [st, serr] = d ? os::Stat(path) : std::pair<gopp::ptr<os::FileInfo>, gopp::error>{};
        if (!d || serr || !st->Mode().IsRegular()) {
            (void)os::RemoveAll(path);
            continue;
        }
        Scanned s{kind, static_cast<std::uint64_t>(st->Size()), mtimeOf(*st), {}};
        if (kind == ObjectKind::tree) {
            auto content = readFile(path);
            auto t = content ? dist::Tree::Decode(*content) : std::nullopt;
            if (!t) {
                (void)os::Remove(path);
                continue;
            }
            s.children = childrenOf(*t);
        }
        auto [pos, fresh] = scanned.emplace(*d, s);
        if (!fresh) {
            // Both a file and a tree object: the tree object is kept.
            Scanned& old = pos->second;
            (void)os::Remove(objectPath(*d, ObjectKind::file));
            if (kind == ObjectKind::tree) old = s;
        }
    }
    // A tree object whose entries aren't all held is removed, and so on up.
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = scanned.begin(); it != scanned.end();) {
            bool complete = true;
            for (const auto& [c, kind] : it->second.children) {
                auto ci = scanned.find(c);
                if (ci == scanned.end() || (kind == ObjectKind::tree && ci->second.kind != ObjectKind::tree)) complete = false;
            }
            if (complete) {
                ++it;
                continue;
            }
            (void)os::Remove(objectPath(it->first, it->second.kind));
            it = scanned.erase(it);
            changed = true;
        }
    }
    for (const auto& [d, s] : scanned) {
        ObjectInfo& o = objects_[d];
        o.kind = s.kind;
        o.size = s.size;
        o.used = s.used;
        size_ += s.size;
    }
    for (const auto& [d, s] : scanned) {
        std::vector<Digest> children;
        for (const auto& c : s.children) children.push_back(c.first);
        std::sort(children.begin(), children.end());
        children.erase(std::unique(children.begin(), children.end()), children.end());
        for (const auto& c : children) objects_[c].parents.push_back(d);
        objects_[d].children = std::move(children);
    }

    // Artifacts: a manifest that doesn't check, or whose objects are gone,
    // is removed.
    for (const auto& [path, name] : below("artifacts")) {
        auto fp = parseHex<32>(name);
        auto content = fp ? readFile(path) : std::nullopt;
        auto m = content ? decodeManifest(*fp, *content) : std::nullopt;
        auto [st, serr] = m ? os::Stat(path) : std::pair<gopp::ptr<os::FileInfo>, gopp::error>{};
        bool ok = m && !serr;
        if (ok) {
            auto root = objects_.find(m->root);
            ok = root != objects_.end() && root->second.kind == ObjectKind::tree && (!m->output || objects_.contains(m->output->digest));
        }
        if (!ok) {
            (void)os::RemoveAll(path);
            continue;
        }
        ArtifactInfo& a = artifacts_[*fp];
        a.root = m->root;
        if (m->output) a.output = m->output->digest;
        a.bytes = static_cast<std::uint64_t>(st->Size());
        a.used = mtimeOf(*st);
        size_ += a.bytes;
        objects_[a.root].artifacts.push_back(*fp);
        if (a.output) objects_[*a.output].artifacts.push_back(*fp);
    }

    // Include records.
    for (const auto& [path, name] : below("includes")) {
        auto base = parseHex<32>(name);
        auto [st, serr] = base ? os::Stat(path) : std::pair<gopp::ptr<os::FileInfo>, gopp::error>{};
        if (!base || serr || !st->Mode().IsRegular()) {
            (void)os::RemoveAll(path);
            continue;
        }
        includes_[*base] = IncludeInfo{static_cast<std::uint64_t>(st->Size()), mtimeOf(*st)};
        size_ += static_cast<std::uint64_t>(st->Size());
    }

    // Nix store paths (DIST-005): a record that doesn't check, or whose NAR
    // object is gone, is removed.
    for (const auto& [path, name] : below("nix")) {
        auto key = parseHex<32>(name);
        auto content = key ? readFile(path) : std::nullopt;
        auto r = content ? decodeNixPath(*content) : std::nullopt;
        auto [st, serr] = r && nixKey(r->name) == *key ? os::Stat(path) : std::pair<gopp::ptr<os::FileInfo>, gopp::error>{};
        bool ok = r && nixKey(r->name) == *key && !serr;
        if (ok) {
            auto o = objects_.find(r->nar_object);
            ok = o != objects_.end() && o->second.kind == ObjectKind::file && o->second.size == r->nar_size;
        }
        if (!ok) {
            (void)os::RemoveAll(path);
            continue;
        }
        nix_[*key] = NixInfo{r->name, r->nar_object, static_cast<std::uint64_t>(st->Size()), mtimeOf(*st)};
        size_ += static_cast<std::uint64_t>(st->Size());
        objects_[r->nar_object].nix_paths.push_back(*key);
    }

    // Holds: each build's log is replayed, expired entries dropped, and the
    // log rewritten with what is left (CACHE-003).
    std::vector<std::string> logs;
    {
        const std::string holds = join(dir_, "holds");
        auto [entries, err] = os::ReadDir(holds);
        for (const auto& e : entries) logs.push_back(join(holds, e->Name()));
    }
    for (const auto& path : logs) {
        auto b = parseHex<16>(filepath::Base(path).view());
        auto content = b ? readFile(path) : std::nullopt;
        (void)os::Remove(path);
        if (!content) continue;
        std::map<Digest, Time> holds, prot;
        auto prune = [&](Time at) {
            std::erase_if(holds, [&](const auto& e) { return at - e.second >= options_.hold_expiry; });
            std::erase_if(prot, [&](const auto& e) { return at - e.second >= options_.hold_expiry; });
        };
        std::istringstream in(*content);
        std::string line;
        while (std::getline(in, line)) {
            line += '\n';
            Parser p{line};
            std::string_view op = p.word();
            if (op == "h" || op == "o") {
                Digest d = p.digest();
                std::uint64_t ms = p.number();
                if (p.ok) (op == "h" ? holds : prot)[d] = fromMs(static_cast<std::int64_t>(ms));
            } else if (op == "x") {
                Digest d = p.digest();
                if (p.ok) holds.erase(d);
            } else if (op == "r") {
                std::uint64_t ms = p.number();
                if (!p.ok) continue;
                Time at = fromMs(static_cast<std::int64_t>(ms));
                prune(at);
                for (auto& e : holds) e.second = at;
                for (auto& e : prot) e.second = at;
            }
        }
        prune(now());
        std::string rewritten;
        for (const auto& [fp, t] : holds) {
            auto a = artifacts_.find(fp);
            if (a == artifacts_.end()) continue;
            a->second.held_by[*b] = t;
            builds_[*b].artifacts.insert(fp);
            rewritten += std::format("h {} {}\n", ident::Hex(fp), toMs(t));
        }
        for (const auto& [d, t] : prot) {
            auto o = objects_.find(d);
            if (o == objects_.end()) continue;
            o->second.protected_by[*b] = t;
            builds_[*b].objects.insert(d);
            rewritten += std::format("o {} {}\n", ident::Hex(d), toMs(t));
        }
        if (!rewritten.empty()) appendHolds(*b, rewritten);
    }
    return std::nullopt;
}

bool SharedStore::held(const ArtifactInfo& a) const {
    return std::ranges::any_of(a.held_by, [&](const auto& e) { return live(e.second); });
}

bool SharedStore::protectedObject(const ObjectInfo& o) const {
    return std::ranges::any_of(o.protected_by, [&](const auto& e) { return live(e.second); });
}

void SharedStore::touch(const std::string& p, Time t) {
    // The modification time only: a zero access time keeps it.
    auto since = t.time_since_epoch();
    auto secs = std::chrono::floor<std::chrono::seconds>(since);
    auto nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(since - secs).count();
    (void)os::Chtimes(p, gopp::time::Time{}, gopp::time::Unix(secs.count(), nsec));
}

void SharedStore::useObject(const Digest& d, ObjectInfo& o) {
    o.used = now();
    touch(objectPath(d, o.kind), o.used);
}

void SharedStore::protect(const BuildId& b, const Digest& d, ObjectInfo& o) {
    bool fresh = !o.protected_by.contains(b) || !live(o.protected_by[b]);
    o.protected_by[b] = now();
    builds_[b].objects.insert(d);
    if (fresh) appendHolds(b, std::format("o {} {}\n", ident::Hex(d), toMs(now())));
}

void SharedStore::appendHolds(const BuildId& b, const std::string& lines) {
    if (lines.empty()) return;
    auto [fd, err] = syscall::Open(holdsPath(b), syscall::O_WRONLY_ | syscall::O_CREAT_ | syscall::O_APPEND_ | syscall::O_CLOEXEC_, 0600);
    if (err) return;
    (void)writeAll(fd, lines);  // holds survive a restart only as far as the disk allows
    (void)syscall::Close(fd);
}

void SharedStore::addObject(const Digest& d, ObjectKind kind, std::uint64_t size, Time used, const Children& children) {
    auto [it, fresh] = objects_.try_emplace(d);
    ObjectInfo& o = it->second;
    if (fresh) {
        o.size = size;
        size_ += size;
    }
    o.kind = kind;
    o.used = used;
    if (kind != ObjectKind::tree) return;
    std::vector<Digest> cs;
    for (const auto& c : children) cs.push_back(c.first);
    std::sort(cs.begin(), cs.end());
    cs.erase(std::unique(cs.begin(), cs.end()), cs.end());
    for (const auto& c : cs) objects_[c].parents.push_back(d);
    objects_[d].children = std::move(cs);
}

void SharedStore::removeObject(const Digest& d, std::vector<Digest>* orphaned) {
    auto it = objects_.find(d);
    if (it == objects_.end()) return;
    ObjectInfo o = std::move(it->second);
    objects_.erase(it);
    (void)os::Remove(objectPath(d, o.kind));
    size_ -= o.size;
    for (const auto& c : o.children) {
        auto ci = objects_.find(c);
        if (ci == objects_.end()) continue;
        auto& ps = ci->second.parents;
        if (auto p = std::find(ps.begin(), ps.end(), d); p != ps.end()) ps.erase(p);
        if (orphaned && ci->second.refs() == 0) orphaned->push_back(c);
    }
    for (const auto& p : o.parents) {
        auto pi = objects_.find(p);
        if (pi != objects_.end()) std::erase(pi->second.children, d);
    }
}

void SharedStore::removeArtifact(const Digest& fp, std::vector<Digest>* orphaned) {
    auto it = artifacts_.find(fp);
    if (it == artifacts_.end()) return;
    ArtifactInfo a = std::move(it->second);
    artifacts_.erase(it);
    (void)os::Remove(artifactPath(fp));
    size_ -= a.bytes;
    std::vector<Digest> refs{a.root};
    if (a.output) refs.push_back(*a.output);
    for (const auto& d : refs) {
        auto oi = objects_.find(d);
        if (oi == objects_.end()) continue;
        auto& as = oi->second.artifacts;
        if (auto p = std::find(as.begin(), as.end(), fp); p != as.end()) as.erase(p);
        if (orphaned && oi->second.refs() == 0) orphaned->push_back(d);
    }
}

void SharedStore::removeNixPath(const Digest& key, std::vector<Digest>* orphaned) {
    auto it = nix_.find(key);
    if (it == nix_.end()) return;
    NixInfo n = std::move(it->second);
    nix_.erase(it);
    (void)os::Remove(nixPath(key));
    size_ -= n.bytes;
    auto oi = objects_.find(n.nar);
    if (oi == objects_.end()) return;
    std::erase(oi->second.nix_paths, key);
    if (orphaned && oi->second.refs() == 0) orphaned->push_back(n.nar);
}

void SharedStore::removeIncludes(const Digest& base) {
    auto it = includes_.find(base);
    if (it == includes_.end()) return;
    size_ -= it->second.bytes;
    includes_.erase(it);
    (void)os::Remove(includePath(base));
}

// An object whose content no longer matches its digest: it is removed, with
// every tree object above it (which would no longer be complete) and every
// artifact that uses them, so that lookups miss and clients rebuild
// (CACHE-002, CACHE-001).
void SharedStore::dropCorrupt(const Digest& d) {
    std::set<Digest> gone;
    std::vector<Digest> todo{d};
    while (!todo.empty()) {
        Digest x = todo.back();
        todo.pop_back();
        auto it = objects_.find(x);
        if (it == objects_.end() || !gone.insert(x).second) continue;
        for (const auto& p : it->second.parents) todo.push_back(p);
    }
    std::set<Digest> artifacts, nixPaths;
    for (const auto& x : gone) {
        for (const auto& fp : objects_[x].artifacts) artifacts.insert(fp);
        for (const auto& k : objects_[x].nix_paths) nixPaths.insert(k);
    }
    for (const auto& fp : artifacts) removeArtifact(fp, nullptr);
    for (const auto& k : nixPaths) removeNixPath(k, nullptr);
    for (const auto& x : gone) removeObject(x, nullptr);
}

void SharedStore::removeSession(std::map<SessionKey, SessionInfo>::iterator it) {
    for (const auto& [path, f] : it->second.files) {
        if (!f.IsFile()) continue;
        if (auto o = objects_.find(f.hash); o != objects_.end() && o->second.sessions > 0) --o->second.sessions;
    }
    size_ -= it->second.bytes;
    sessions_.erase(it);
}

void SharedStore::dropSessions(const BuildId& build) {
    for (auto it = sessions_.lower_bound(SessionKey{build, {}, {}}); it != sessions_.end() && it->first.build == build;) {
        auto next = std::next(it);
        removeSession(it);
        it = next;
    }
}

void SharedStore::pruneSessions() {
    const Time t = now();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        auto next = std::next(it);
        if (t - it->second.uploaded >= SessionArtifactLifetime) removeSession(it);
        it = next;
    }
}

void SharedStore::pruneExpired() {
    pruneSessions();  // ENGINE-016 rule 6
    for (auto it = builds_.begin(); it != builds_.end();) {
        const BuildId& b = it->first;
        BuildHolds& h = it->second;
        std::erase_if(h.artifacts, [&](const Digest& fp) {
            auto a = artifacts_.find(fp);
            if (a == artifacts_.end()) return true;
            auto e = a->second.held_by.find(b);
            if (e != a->second.held_by.end() && live(e->second)) return false;
            a->second.held_by.erase(b);
            return true;
        });
        std::erase_if(h.objects, [&](const Digest& d) {
            auto o = objects_.find(d);
            if (o == objects_.end()) return true;
            auto e = o->second.protected_by.find(b);
            if (e != o->second.protected_by.end() && live(e->second)) return false;
            o->second.protected_by.erase(b);
            return true;
        });
        if (h.artifacts.empty() && h.objects.empty()) {
            (void)os::Remove(holdsPath(b));
            it = builds_.erase(it);
        } else {
            ++it;
        }
    }
}

bool SharedStore::holdsChild(const Digest& d, ObjectKind kind) const {
    auto it = objects_.find(d);
    return it != objects_.end() && (kind != ObjectKind::tree || it->second.kind == ObjectKind::tree);
}

EvictionReport SharedStore::evict(std::uint64_t need, const std::set<Digest>& keep) {
    pruneExpired();
    enum Type { artifact, include, nixPath, object };
    using Candidate = std::tuple<Time, int, Digest>;
    std::priority_queue<Candidate, std::vector<Candidate>, std::greater<>> heap;
    auto evictable = [&](const Digest& d, const ObjectInfo& o) { return o.refs() == 0 && !keep.contains(d) && !protectedObject(o); };
    for (const auto& [fp, a] : artifacts_) {
        if (!held(a)) heap.emplace(a.used, artifact, fp);
    }
    for (const auto& [base, i] : includes_) heap.emplace(i.used, include, base);
    // Nix store paths, least recently used first as artifacts (DIST-005);
    // their NARs go once nothing else references them.
    for (const auto& [key, n] : nix_) {
        if (!keep.contains(n.nar)) heap.emplace(n.used, nixPath, key);
    }
    for (const auto& [d, o] : objects_) {
        if (evictable(d, o)) heap.emplace(o.used, object, d);
    }
    EvictionReport r;
    std::vector<Digest> orphaned;
    while (r.bytes < need && !heap.empty()) {
        auto [type, key] = std::pair(std::get<1>(heap.top()), std::get<2>(heap.top()));
        heap.pop();
        orphaned.clear();
        if (type == artifact) {
            auto it = artifacts_.find(key);
            if (it == artifacts_.end() || held(it->second)) continue;
            r.bytes += it->second.bytes;
            ++r.artifacts;
            removeArtifact(key, &orphaned);
        } else if (type == include) {
            auto it = includes_.find(key);
            if (it == includes_.end()) continue;
            r.bytes += it->second.bytes;
            ++r.include_records;
            removeIncludes(key);
        } else if (type == nixPath) {
            auto it = nix_.find(key);
            if (it == nix_.end()) continue;
            r.bytes += it->second.bytes;
            ++r.nix_paths;
            removeNixPath(key, &orphaned);
        } else {
            auto it = objects_.find(key);
            if (it == objects_.end() || !evictable(key, it->second)) continue;
            r.bytes += it->second.size;
            ++r.objects;
            removeObject(key, &orphaned);
        }
        for (const auto& d : orphaned) {
            auto it = objects_.find(d);
            if (it != objects_.end() && evictable(d, it->second)) heap.emplace(it->second.used, object, d);
        }
    }
    if ((r.artifacts || r.include_records || r.nix_paths || r.objects) && options_.on_evict) options_.on_evict(r);
    return r;
}

namespace {

void addReport(EvictionReport& total, const EvictionReport& r) {
    total.artifacts += r.artifacts;
    total.include_records += r.include_records;
    total.nix_paths += r.nix_paths;
    total.objects += r.objects;
    total.bytes += r.bytes;
}

}  // namespace

EvictionReport SharedStore::EvictToLimit() {
    std::lock_guard lock(mu_);
    EvictionReport r;
    if (size_ > limit_) {
        r = evict(size_ - limit_, {});
    } else {
        pruneExpired();
    }
    // The minimum of free space, whatever else uses the file system
    // (CACHE-002 rule 15).
    (void)evictForFree(minFree_, {}, &r);
    return r;
}

std::optional<std::uint64_t> SharedStore::evictForFree(std::uint64_t want, const std::set<Digest>& keep, EvictionReport* total) {
    auto free = options_.free_space();
    // Eviction frees what the store counts, which may differ a little from
    // what the file system frees: again until it is enough or nothing more
    // goes.
    while (free && *free < want) {
        EvictionReport r = evict(want - *free, keep);
        if (total) addReport(*total, r);
        if (r.bytes == 0 && r.artifacts == 0 && r.include_records == 0 && r.nix_paths == 0 && r.objects == 0) break;
        free = options_.free_space();
    }
    return free;
}

// Makes room for bytes more: within the size limit by evicting what isn't
// held (held artifacts may keep it over the limit, CACHE-002 rule 10), and
// on the disk, keeping its minimum of free space after the upload by
// evicting what isn't held, and refusing the upload when it can't
// (CACHE-002 rule 15).
Status SharedStore::ensureRoom(std::uint64_t bytes, const std::set<Digest>& keep) {
    if (size_ + bytes > limit_) evict(size_ + bytes - limit_, keep);
    std::uint64_t want = bytes > UINT64_MAX - minFree_ ? UINT64_MAX : bytes + minFree_;
    auto free = evictForFree(want, keep, nullptr);
    if (free && *free < want) {
        return exhausted(std::format("the shared cache is out of space: {} bytes to store, {} bytes free, and it keeps at least {} bytes free",
                                     bytes, *free, minFree_));
    }
    return std::nullopt;
}

Result<bool> SharedStore::commitObject(const BuildId* b, const Digest& d, ObjectKind kind, const std::string& tmp, std::uint64_t size,
                                       const Children& children) {
    auto it = objects_.find(d);
    if (it != objects_.end() && (it->second.kind == ObjectKind::tree || kind == ObjectKind::file)) {
        (void)os::Remove(tmp);
        useObject(d, it->second);
        if (b) protect(*b, d, it->second);
        return true;
    }
    const std::string to = objectPath(d, kind);
    (void)os::MkdirAll(filepath::Dir(to), 0777);
    if (auto rerr = os::Rename(tmp, to)) {
        (void)os::Remove(tmp);
        return writeError(to, codeOf(rerr));
    }
    if (it != objects_.end()) (void)os::Remove(objectPath(d, ObjectKind::file));  // now a tree object
    addObject(d, kind, size, now(), children);
    touch(to, now());
    if (b) protect(*b, d, objects_[d]);
    return false;
}

// ------------------------------------------------------------ Cache

Result<std::vector<bool>> SharedStore::Lookup(const BuildId& build, const std::vector<LookupEntry>& entries) {
    if (entries.size() > MaxLookupEntries) return invalid(std::format("{} lookups are over the limit of {}", entries.size(), MaxLookupEntries));
    std::lock_guard lock(mu_);
    std::vector<bool> hits;
    std::string log;
    for (const auto& e : entries) {
        if (e.include_match) {
            // The client matched this record: it moves first (IDENT-002).
            const Digest& base = e.include_match->base;
            if (auto records = readIncludes(base)) {
                auto it = std::find_if(records->begin(), records->end(), [&](const auto& r) { return r.id == e.include_match->record_id; });
                if (it != records->end()) {
                    std::rotate(records->begin(), it, it + 1);
                    writeIncludes(base, *records);
                }
            }
        }
        auto it = artifacts_.find(e.fingerprint);
        if (it == artifacts_.end()) {
            hits.push_back(false);
            continue;
        }
        Time t = now();
        it->second.used = t;
        touch(artifactPath(e.fingerprint), t);
        it->second.held_by[build] = t;
        builds_[build].artifacts.insert(e.fingerprint);
        log += std::format("h {} {}\n", ident::Hex(e.fingerprint), toMs(t));
        hits.push_back(true);
    }
    appendHolds(build, log);
    return hits;
}

Status SharedStore::RenewHolds(const BuildId& build) {
    std::lock_guard lock(mu_);
    auto it = builds_.find(build);
    if (it == builds_.end()) return std::nullopt;
    Time t = now();
    std::erase_if(it->second.artifacts, [&](const Digest& fp) {
        auto a = artifacts_.find(fp);
        if (a == artifacts_.end()) return true;
        auto e = a->second.held_by.find(build);
        if (e == a->second.held_by.end()) return true;
        if (!live(e->second)) {
            a->second.held_by.erase(e);
            return true;
        }
        e->second = t;
        return false;
    });
    std::erase_if(it->second.objects, [&](const Digest& d) {
        auto o = objects_.find(d);
        if (o == objects_.end()) return true;
        auto e = o->second.protected_by.find(build);
        if (e == o->second.protected_by.end()) return true;
        if (!live(e->second)) {
            o->second.protected_by.erase(e);
            return true;
        }
        e->second = t;
        return false;
    });
    if (it->second.artifacts.empty() && it->second.objects.empty()) {
        (void)os::Remove(holdsPath(build));
        builds_.erase(it);
        return std::nullopt;
    }
    appendHolds(build, std::format("r {}\n", toMs(t)));
    return std::nullopt;
}

Status SharedStore::ReleaseHolds(const BuildId& build, const std::vector<Digest>& fingerprints, bool all) {
    std::lock_guard lock(mu_);
    // The build's session artifacts go with all of its holds (ENGINE-016
    // rule 6).
    if (all) dropSessions(build);
    auto it = builds_.find(build);
    if (it == builds_.end()) return std::nullopt;
    if (all) {
        for (const auto& fp : it->second.artifacts) {
            if (auto a = artifacts_.find(fp); a != artifacts_.end()) a->second.held_by.erase(build);
        }
        for (const auto& d : it->second.objects) {
            if (auto o = objects_.find(d); o != objects_.end()) o->second.protected_by.erase(build);
        }
        builds_.erase(it);
        (void)os::Remove(holdsPath(build));
        return std::nullopt;
    }
    std::string log;
    for (const auto& fp : fingerprints) {
        if (!it->second.artifacts.erase(fp)) continue;
        if (auto a = artifacts_.find(fp); a != artifacts_.end()) a->second.held_by.erase(build);
        log += std::format("x {}\n", ident::Hex(fp));
    }
    appendHolds(build, log);
    return std::nullopt;
}

Status SharedStore::PutSessionArtifact(const SessionKey& key, std::vector<FileEntry> files) {
    if (key.task_instance.empty()) return invalid("the session artifact's task_instance is empty");
    if (key.artifact.empty()) return invalid("the session artifact's name is empty");
    std::sort(files.begin(), files.end(), [](const FileEntry& a, const FileEntry& b) { return a.path < b.path; });
    for (std::size_t k = 0; k < files.size(); ++k) {
        const auto& f = files[k];
        if (!validPath(f.path)) return invalid(std::format("\"{}\" isn't a valid path of an artifact's file", f.path));
        if (k > 0 && files[k - 1].path == f.path) return invalid(std::format("\"{}\" is listed twice", f.path));
        if (f.IsDirectory() && (f.size != 0 || f.executable || f.hash != Digest{} || f.IsLink())) {
            return invalid(std::format("the empty directory \"{}\" has a size, hash, executable flag or link target", f.path));
        }
        if (f.IsLink() && (f.size != 0 || f.executable || f.hash != Digest{})) {
            return invalid(std::format("the symbolic link \"{}\" has a size, hash or executable flag", f.path));
        }
    }
    std::lock_guard lock(mu_);
    pruneSessions();
    auto existing = sessions_.find(key);
    std::uint64_t bytes = 0;
    std::set<Digest> keep;
    for (const auto& f : files) {
        // A path another part gave (ENGINE-016, contracts/cache.proto).
        if (existing != sessions_.end() && existing->second.files.contains(f.path)) {
            return invalid(std::format("\"{}\" is already a file of the session artifact \"{}\" of {}", f.path, key.artifact, key.task_instance));
        }
        bytes += f.path.size() + 64;
        if (!f.IsFile()) continue;
        auto it = objects_.find(f.hash);
        if (it == objects_.end()) return precondition(std::format("the file \"{}\" ({}) isn't in the store", f.path, ident::Hex(f.hash)));
        if (it->second.size != f.size) {
            return invalid(std::format("the file \"{}\" has {} bytes in the store, not {}", f.path, it->second.size, f.size));
        }
        keep.insert(f.hash);
    }
    // Counted against the size as an artifact is (CACHE-002).
    if (auto e = ensureRoom(bytes, keep)) return e;
    // ensureRoom may have evicted; the objects are kept.
    auto [it, fresh] = sessions_.try_emplace(key);
    if (fresh) it->second.uploaded = now();
    for (auto& f : files) {
        if (f.IsFile()) ++objects_.at(f.hash).sessions;
        it->second.files.emplace(f.path, std::move(f));
    }
    it->second.bytes += bytes;
    size_ += bytes;
    return std::nullopt;
}

Result<std::vector<FileEntry>> SharedStore::GetSessionArtifact(const SessionKey& key) {
    std::lock_guard lock(mu_);
    pruneSessions();
    auto it = sessions_.find(key);
    if (it == sessions_.end()) {
        return notFound(std::format("the shared cache holds no session artifact \"{}\" of {} for the build", key.artifact, key.task_instance));
    }
    std::vector<FileEntry> out;
    for (const auto& [path, f] : it->second.files) out.push_back(f);
    return out;
}

Result<SharedArtifact> SharedStore::GetArtifact(const Digest& fingerprint) {
    std::lock_guard lock(mu_);
    auto it = artifacts_.find(fingerprint);
    if (it == artifacts_.end()) return notFound(std::format("the shared cache doesn't hold the artifact {}", ident::Hex(fingerprint)));
    auto content = readFile(artifactPath(fingerprint));
    auto m = content ? decodeManifest(fingerprint, *content) : std::nullopt;
    if (!m || m->root != it->second.root) {
        // Damaged on the server's disk: removed, and answered as not held.
        removeArtifact(fingerprint, nullptr);
        return notFound(std::format("the shared cache doesn't hold the artifact {}", ident::Hex(fingerprint)));
    }
    it->second.used = now();
    touch(artifactPath(fingerprint), it->second.used);
    return *m;
}

Result<bool> SharedStore::PutArtifact(const Digest& fingerprint, std::vector<FileEntry> files, std::optional<OutputRef> output) {
    // The manifest first (INVALID_ARGUMENT).
    if (output && output->size == 0) output.reset();  // no output and no object
    std::sort(files.begin(), files.end(), [](const FileEntry& a, const FileEntry& b) { return a.path < b.path; });
    std::set<std::string> dirs;
    for (std::size_t k = 0; k < files.size(); ++k) {
        const auto& f = files[k];
        if (!validPath(f.path)) return invalid(std::format("\"{}\" isn't a valid path of an artifact's file", f.path));
        if (k > 0 && files[k - 1].path == f.path) return invalid(std::format("\"{}\" is listed twice", f.path));
        for (auto slash = f.path.find('/'); slash != std::string::npos; slash = f.path.find('/', slash + 1)) dirs.insert(f.path.substr(0, slash));
    }
    for (const auto& f : files) {
        if (f.IsDirectory()) {
            // An empty directory has its path and nothing else, and nothing
            // of the upload lies below it (CACHE-005).
            if (f.size != 0 || f.executable || f.hash != Digest{} || f.IsLink()) {
                return invalid(std::format("the empty directory \"{}\" has a size, hash, executable flag or link target", f.path));
            }
            if (dirs.contains(f.path)) return invalid(std::format("the empty directory \"{}\" has an entry below it", f.path));
            continue;
        }
        if (dirs.contains(f.path)) return invalid(std::format("\"{}\" is both a file and a directory", f.path));
        if (f.IsLink() && (f.size != 0 || f.executable || f.hash != Digest{})) {
            return invalid(std::format("the symbolic link \"{}\" has a size, hash or executable flag", f.path));
        }
    }
    // Its symbolic links keep CACHE-004's target rule, or the whole upload
    // is refused.
    if (auto e = CheckLinks(files)) return invalid(*e);

    std::lock_guard lock(mu_);
    if (auto it = artifacts_.find(fingerprint); it != artifacts_.end()) {
        // Never replaced (CACHE-INV-003); the upload counts as succeeded.
        it->second.used = now();
        touch(artifactPath(fingerprint), it->second.used);
        return true;
    }
    std::set<Digest> keep;
    for (const auto& f : files) {
        if (!f.IsFile()) continue;  // a link or an empty directory: no object
        auto it = objects_.find(f.hash);
        if (it == objects_.end()) return precondition(std::format("the file \"{}\" ({}) isn't in the store", f.path, ident::Hex(f.hash)));
        if (it->second.size != f.size) {
            return invalid(std::format("the file \"{}\" has {} bytes in the store, not {}", f.path, it->second.size, f.size));
        }
        keep.insert(f.hash);
    }
    if (output) {
        auto it = objects_.find(output->digest);
        if (it == objects_.end()) return precondition(std::format("the output {} isn't in the store", ident::Hex(output->digest)));
        if (it->second.size != output->size) {
            return invalid(std::format("the output has {} bytes in the store, not {}", it->second.size, output->size));
        }
        keep.insert(output->digest);
    }

    // The artifact's tree objects (DIST-003), children before parents.
    struct NewTree {
        Digest digest;
        std::string content;
        Children children;
    };
    std::vector<NewTree> trees;
    struct Node {
        std::map<std::string, Node> dirs;
        std::map<std::string, const FileEntry*> files;
    };
    Node top;
    for (const auto& f : files) {
        Node* n = &top;
        std::string_view rest = f.path;
        for (auto slash = rest.find('/'); slash != std::string_view::npos; slash = rest.find('/')) {
            n = &n->dirs[std::string(rest.substr(0, slash))];
            rest.remove_prefix(slash + 1);
        }
        // An empty directory is a directory entry whose tree object is
        // empty (CACHE-005).
        if (f.IsDirectory()) n->dirs[std::string(rest)];
        else n->files[std::string(rest)] = &f;
    }
    std::function<dist::TreeEntry(const Node&, const std::string&)> build = [&](const Node& n, const std::string& name) {
        dist::Tree t;
        auto d = n.dirs.begin();
        auto f = n.files.begin();
        while (d != n.dirs.end() || f != n.files.end()) {
            if (f == n.files.end() || (d != n.dirs.end() && d->first < f->first)) {
                t.entries.push_back(build(d->second, d->first));
                ++d;
            } else {
                const FileEntry& e = *f->second;
                if (e.IsLink()) {
                    // No object and no bytes (CACHE-004).
                    t.entries.push_back(dist::TreeEntry{f->first, dist::EntryKind::symlink, {}, 0, 0, e.link_target});
                } else {
                    t.entries.push_back(dist::TreeEntry{f->first, e.executable ? dist::EntryKind::executable : dist::EntryKind::file, e.hash, e.size, 1, {}});
                }
                ++f;
            }
        }
        dist::TreeEntry e{name, dist::EntryKind::directory, {}, 0, 1, {}};
        for (const auto& c : t.entries) {
            e.size += c.size;
            e.objects += c.objects;
        }
        std::string content = t.Encode();
        e.digest = dist::ObjectDigest(content);
        trees.push_back(NewTree{e.digest, std::move(content), childrenOf(t)});
        return e;
    };
    Digest root = build(top, "").digest;

    SharedArtifact a{fingerprint, std::move(files), root, output};
    std::string manifest = encodeManifest(a);
    std::uint64_t bytes = manifest.size();
    for (const auto& t : trees) {
        keep.insert(t.digest);
        if (!holdsChild(t.digest, ObjectKind::tree)) bytes += t.content.size();
    }
    if (auto err = ensureRoom(bytes, keep)) return *err;

    for (const auto& t : trees) {
        if (holdsChild(t.digest, ObjectKind::tree)) {
            useObject(t.digest, objects_[t.digest]);
            continue;
        }
        const std::string tmp = tmpPath();
        if (int err = createFile(tmp, t.content, 0400)) return writeError(tmp, err);
        // Not protected by a build: the artifact references it.
        auto r = commitObject(nullptr, t.digest, ObjectKind::tree, tmp, t.content.size(), t.children);
        if (auto* e = std::get_if<StoreError>(&r)) return *e;
    }

    // Visible in one step: one rename of the complete manifest.
    const std::string tmp = tmpPath();
    if (int err = createFile(tmp, manifest, 0600)) return writeError(tmp, err);
    const std::string to = artifactPath(fingerprint);
    (void)os::MkdirAll(filepath::Dir(to), 0777);
    if (auto rerr = os::Rename(tmp, to)) {
        (void)os::Remove(tmp);
        return writeError(to, codeOf(rerr));
    }
    ArtifactInfo& info = artifacts_[fingerprint];
    info.root = root;
    if (output) info.output = output->digest;
    info.bytes = manifest.size();
    info.used = now();
    touch(to, info.used);
    size_ += info.bytes;
    objects_[root].artifacts.push_back(fingerprint);
    if (output) objects_[output->digest].artifacts.push_back(fingerprint);
    return false;
}

std::optional<std::vector<SharedIncludeRecord>> SharedStore::readIncludes(const Digest& base) {
    if (!includes_.contains(base)) return std::nullopt;
    auto content = readFile(includePath(base));
    auto records = content ? decodeIncludes(*content) : std::nullopt;
    if (!records) {
        removeIncludes(base);  // damaged on the server's disk: dropped
        return std::nullopt;
    }
    return records;
}

Status SharedStore::writeIncludes(const Digest& base, const std::vector<SharedIncludeRecord>& records) {
    std::string content = encodeIncludes(records);
    const std::string tmp = tmpPath();
    if (int err = createFile(tmp, content, 0600)) return writeError(tmp, err);
    const std::string to = includePath(base);
    (void)os::MkdirAll(filepath::Dir(to), 0777);
    if (auto rerr = os::Rename(tmp, to)) {
        (void)os::Remove(tmp);
        return writeError(to, codeOf(rerr));
    }
    IncludeInfo& info = includes_[base];
    size_ -= info.bytes;
    info.bytes = content.size();
    size_ += info.bytes;
    info.used = now();
    touch(to, info.used);
    return std::nullopt;
}

Result<std::vector<SharedIncludeRecord>> SharedStore::GetIncludeRecords(const Digest& base) {
    std::lock_guard lock(mu_);
    auto records = readIncludes(base);
    if (!records) return std::vector<SharedIncludeRecord>{};
    IncludeInfo& info = includes_[base];
    info.used = now();
    touch(includePath(base), info.used);
    return *records;
}

Status SharedStore::AddIncludeRecords(const std::vector<NewIncludeRecord>& records) {
    if (records.size() > MaxAddIncludeRecords) {
        return invalid(std::format("{} include records are over the limit of {}", records.size(), MaxAddIncludeRecords));
    }
    std::lock_guard lock(mu_);
    std::uint64_t bytes = 0;
    for (const auto& r : records) {
        for (const auto& h : r.headers) bytes += h.path.size() + 80;
    }
    if (auto err = ensureRoom(bytes, {})) return *err;
    for (const auto& n : records) {
        SharedIncludeRecord r;
        r.headers = n.headers;
        std::stable_sort(r.headers.begin(), r.headers.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
        r.id = IncludeRecordId(r.headers);
        auto existing = readIncludes(n.base).value_or(std::vector<SharedIncludeRecord>{});
        std::erase_if(existing, [&](const auto& e) { return e.id == r.id; });
        existing.insert(existing.begin(), std::move(r));
        if (existing.size() > MaxSharedIncludeRecords) existing.resize(MaxSharedIncludeRecords);
        if (auto err = writeIncludes(n.base, existing)) return err;
    }
    return std::nullopt;
}

// ------------------------------------------------------------ Nix store paths (DIST-005)

Result<std::vector<NixPathRecord>> SharedStore::GetNixPaths(const std::vector<std::string>& names) {
    if (names.size() > MaxNixPaths) return invalid(std::format("{} Nix store paths are over the limit of {}", names.size(), MaxNixPaths));
    std::lock_guard lock(mu_);
    std::map<std::string, NixPathRecord> out;
    for (const auto& name : names) {
        Digest key = nixKey(name);
        auto it = nix_.find(key);
        if (it == nix_.end() || out.contains(name)) continue;
        auto content = readFile(nixPath(key));
        auto r = content ? decodeNixPath(*content) : std::nullopt;
        if (!r || r->name != name || !objects_.contains(r->nar_object)) {
            removeNixPath(key, nullptr);  // damaged on the server's disk: answered as not held
            continue;
        }
        it->second.used = now();
        touch(nixPath(key), it->second.used);
        out[name] = std::move(*r);
    }
    std::vector<NixPathRecord> v;
    for (auto& [n, r] : out) v.push_back(std::move(r));
    return v;
}

Status SharedStore::PutNixPaths(std::vector<NixPathRecord> paths) {
    if (paths.size() > MaxNixPaths) return invalid(std::format("{} Nix store paths are over the limit of {}", paths.size(), MaxNixPaths));
    // The records first (INVALID_ARGUMENT).
    std::map<std::string, std::size_t> byName;
    for (std::size_t k = 0; k < paths.size(); ++k) {
        auto& r = paths[k];
        if (!ValidStorePathName(r.name)) return invalid(std::format("\"{}\" isn't the name of a Nix store path", r.name));
        std::string_view h = r.nar_hash;
        if (!h.starts_with("sha256:") || h.size() != 7 + 52 || h.substr(7).find_first_not_of("0123456789abcdfghijklmnpqrsvwxyz") != std::string_view::npos) {
            return invalid(std::format("the NAR hash of the Nix store path {} isn't sha256:<nix base32>: \"{}\"", r.name, r.nar_hash));
        }
        for (const auto& ref : r.references) {
            if (!ValidStorePathName(ref)) return invalid(std::format("the Nix store path {} references \"{}\", which isn't the name of one", r.name, ref));
        }
        std::sort(r.references.begin(), r.references.end());
        r.references.erase(std::unique(r.references.begin(), r.references.end()), r.references.end());
        auto [it, fresh] = byName.emplace(r.name, k);
        if (!fresh && !(paths[it->second] == r)) return invalid(std::format("the Nix store path {} is in the request twice, with different records", r.name));
    }
    // Each new one's NAR: a file object of its size, whose content matches
    // its digest and the record's NAR hash; checked outside the lock, in
    // chunks, never all in memory.
    auto missing = [](const NixPathRecord& r) {
        return invalid(std::format("the NAR object {} of the Nix store path {} isn't in the object store", ident::Hex(r.nar_object), r.name));
    };
    std::vector<std::pair<std::size_t, int>> check;
    struct CloseAll {
        std::vector<std::pair<std::size_t, int>>& fds;
        ~CloseAll() {
            for (auto& [k, fd] : fds) (void)syscall::Close(fd);
        }
    } closeAll{check};
    {
        std::lock_guard lock(mu_);
        for (const auto& [name, k] : byName) {
            const auto& r = paths[k];
            if (nix_.contains(nixKey(name))) continue;
            auto o = objects_.find(r.nar_object);
            if (o == objects_.end() || o->second.kind != ObjectKind::file) return missing(r);
            if (o->second.size != r.nar_size) {
                return invalid(std::format("the NAR object {} of the Nix store path {} has {} bytes, not its NAR size, {}", ident::Hex(r.nar_object), r.name,
                                           o->second.size, r.nar_size));
            }
            int fd = openRead(objectPath(r.nar_object, ObjectKind::file));
            if (fd < 0) return missing(r);
            check.emplace_back(k, fd);
        }
    }
    for (const auto& [k, fd] : check) {
        const auto& r = paths[k];
        ident::Hasher blake;
        ident::NarHasher nar;
        std::string buf(MaxChunk, '\0');
        bool ok = true;
        for (std::uint64_t off = 0; ok && off < r.nar_size;) {
            std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), r.nar_size - off));
            ok = preadAll(fd, buf.data(), n, off);
            blake.Update(std::string_view(buf.data(), n));
            nar.Write(std::string_view(buf.data(), n));
            off += n;
        }
        if (!ok || blake.Final() != r.nar_object) return missing(r);
        std::string got = nar.Final();
        if (got != r.nar_hash) {
            return invalid(std::format("the NAR object {} of the Nix store path {} doesn't match the NAR hash of its record: it is {}, not {}",
                                       ident::Hex(r.nar_object), r.name, got, r.nar_hash));
        }
    }
    // Then all of them, in one step.
    std::lock_guard lock(mu_);
    std::set<Digest> keep;
    std::uint64_t bytes = 0;
    std::map<std::size_t, std::string> encoded;
    for (const auto& [name, k] : byName) {
        if (nix_.contains(nixKey(name))) continue;
        if (!objects_.contains(paths[k].nar_object)) return missing(paths[k]);
        keep.insert(paths[k].nar_object);
        encoded[k] = encodeNixPath(paths[k]);
        bytes += encoded[k].size();
    }
    if (auto err = ensureRoom(bytes, keep)) return *err;
    for (const auto& [name, k] : byName) {
        const auto& r = paths[k];
        Digest key = nixKey(name);
        if (auto it = nix_.find(key); it != nix_.end()) {
            it->second.used = now();
            touch(nixPath(key), it->second.used);
            continue;
        }
        auto o = objects_.find(r.nar_object);
        if (o == objects_.end()) return missing(r);  // evicted meanwhile
        const std::string& content = encoded[k];
        const std::string tmp = tmpPath();
        if (int err = createFile(tmp, content, 0600)) return writeError(tmp, err);
        const std::string to = nixPath(key);
        (void)os::MkdirAll(filepath::Dir(to), 0777);
        if (auto rerr = os::Rename(tmp, to)) {
            (void)os::Remove(tmp);
            return writeError(to, codeOf(rerr));
        }
        nix_[key] = NixInfo{r.name, r.nar_object, content.size(), now()};
        size_ += content.size();
        touch(to, now());
        o->second.nix_paths.push_back(key);
        useObject(r.nar_object, o->second);
    }
    return std::nullopt;
}

// ------------------------------------------------------------ ObjectStore

Result<std::vector<Digest>> SharedStore::FindMissing(const BuildId& build, const std::vector<Digest>& digests) {
    if (digests.size() > MaxFindMissingDigests) {
        return invalid(std::format("{} digests are over the limit of {}", digests.size(), MaxFindMissingDigests));
    }
    std::lock_guard lock(mu_);
    std::vector<Digest> missing;
    for (const auto& d : digests) {
        auto it = objects_.find(d);
        if (it == objects_.end()) {
            missing.push_back(d);
            continue;
        }
        useObject(d, it->second);
        protect(build, d, it->second);
    }
    return missing;
}

Status SharedStore::PutObjects(const BuildId& build, const std::vector<Object>& objects) {
    std::uint64_t total = 0;
    for (const auto& o : objects) total += o.content.size();
    if (total > MaxBatchContent) return invalid(std::format("{} bytes of objects are over the limit of {}", total, MaxBatchContent));
    // Every object against its digest, and every tree object decoded, before
    // anything is stored (INVALID_ARGUMENT).
    std::map<Digest, Children> treeChildren;
    std::map<Digest, ObjectKind> batch;
    for (const auto& o : objects) {
        if (o.kind != ObjectKind::file && o.kind != ObjectKind::tree) return invalid(std::format("the object {} has no kind", ident::Hex(o.digest)));
        if (dist::ObjectDigest(o.content) != o.digest) return invalid(std::format("the object {} doesn't match its digest", ident::Hex(o.digest)));
        if (o.kind == ObjectKind::tree) {
            auto t = dist::Tree::Decode(o.content);
            if (!t) return invalid(std::format("the tree object {} can't be decoded", ident::Hex(o.digest)));
            treeChildren[o.digest] = childrenOf(*t);
            batch[o.digest] = ObjectKind::tree;
        } else {
            batch.try_emplace(o.digest, ObjectKind::file);
        }
    }

    // Written aside before taking the lock.
    struct Pending {
        const Object* object;
        std::string tmp;
    };
    std::vector<Pending> pending;
    std::set<Digest> seen;
    auto cleanup = [&] {
        for (const auto& p : pending) (void)os::Remove(p.tmp);
    };
    for (const auto& o : objects) {
        // A digest twice in the batch is written once, as a tree if it is one.
        if (batch[o.digest] != o.kind || !seen.insert(o.digest).second) continue;
        const std::string tmp = tmpPath();
        if (int err = createFile(tmp, o.content, 0400)) {
            cleanup();
            return writeError(tmp, err);
        }
        pending.push_back(Pending{&o, tmp});
    }

    std::lock_guard lock(mu_);
    // A tree object's entries must be held or in the batch, so that a held
    // tree is always complete (FAILED_PRECONDITION).
    std::set<Digest> keep;
    for (const auto& [d, children] : treeChildren) {
        for (const auto& [c, kind] : children) {
            auto b = batch.find(c);
            bool inBatch = b != batch.end() && (kind != ObjectKind::tree || b->second == ObjectKind::tree);
            if (!inBatch && !holdsChild(c, kind)) {
                cleanup();
                return precondition(std::format("the tree object {} lists {}, which isn't in the store", ident::Hex(d), ident::Hex(c)));
            }
            keep.insert(c);
        }
    }
    std::uint64_t bytes = 0;
    for (const auto& p : pending) {
        keep.insert(p.object->digest);
        if (!objects_.contains(p.object->digest)) bytes += p.object->content.size();
    }
    if (auto err = ensureRoom(bytes, keep)) {
        cleanup();
        return err;
    }
    // Files first, then tree objects once the trees they list are in.
    std::vector<Pending> order;
    for (const auto& p : pending) {
        if (p.object->kind == ObjectKind::file) order.push_back(p);
    }
    std::vector<Pending> rest;
    for (const auto& p : pending) {
        if (p.object->kind == ObjectKind::tree) rest.push_back(p);
    }
    std::set<Digest> placed;
    while (!rest.empty()) {
        std::size_t before = rest.size();
        std::erase_if(rest, [&](const Pending& p) {
            for (const auto& [c, kind] : treeChildren[p.object->digest]) {
                if (kind == ObjectKind::tree && batch.contains(c) && batch[c] == ObjectKind::tree && !placed.contains(c)) return false;
            }
            order.push_back(p);
            placed.insert(p.object->digest);
            return true;
        });
        if (rest.size() == before) break;  // can't happen: digests make cycles impossible
    }
    for (std::size_t k = 0; k < order.size(); ++k) {
        const Object& o = *order[k].object;
        auto r = commitObject(&build, o.digest, o.kind, order[k].tmp, o.content.size(),
                              o.kind == ObjectKind::tree ? treeChildren[o.digest] : Children{});
        if (auto* e = std::get_if<StoreError>(&r)) {
            for (std::size_t j = k + 1; j < order.size(); ++j) (void)os::Remove(order[j].tmp);
            return *e;
        }
    }
    return std::nullopt;
}

Result<std::unique_ptr<ObjectWriter>> SharedStore::WriteObject(const BuildId& build, const Digest& digest, std::uint64_t size) {
    {
        std::lock_guard lock(mu_);
        if (auto it = objects_.find(digest); it != objects_.end()) {
            useObject(digest, it->second);
            protect(build, digest, it->second);
            return std::unique_ptr<ObjectWriter>(new ObjectWriter(*this, build, digest, size, true, -1, {}));
        }
        if (auto err = ensureRoom(size, {})) return *err;
    }
    const std::string tmp = tmpPath();
    auto [fd, oerr] = syscall::Open(tmp, syscall::O_WRONLY_ | syscall::O_CREAT_ | syscall::O_EXCL_ | syscall::O_CLOEXEC_, 0600);
    if (oerr) return writeError(tmp, codeOf(oerr));
    return std::unique_ptr<ObjectWriter>(new ObjectWriter(*this, build, digest, size, false, fd, tmp));
}

Result<SharedStore::GetObjectsResult> SharedStore::GetObjects(const std::vector<Digest>& digests) {
    struct Opened {
        Digest digest;
        ObjectKind kind;
        std::uint64_t size;
        int fd;
    };
    std::vector<Opened> open;
    GetObjectsResult out;
    {
        std::lock_guard lock(mu_);
        std::uint64_t total = 0;
        for (const auto& d : digests) {
            if (auto it = objects_.find(d); it != objects_.end()) total += it->second.size;
        }
        if (total > MaxBatchContent) return invalid(std::format("{} bytes of objects are over the limit of {}", total, MaxBatchContent));
        for (const auto& d : digests) {
            auto it = objects_.find(d);
            if (it == objects_.end()) {
                out.missing.push_back(d);
                continue;
            }
            int fd = openRead(objectPath(d, it->second.kind));
            open.push_back(Opened{d, it->second.kind, it->second.size, fd});
        }
    }
    // Read and checked outside the lock; a file that doesn't match its
    // digest is never served (CACHE-002).
    std::vector<Digest> corrupt;
    for (const auto& o : open) {
        std::string content(static_cast<std::size_t>(o.size), '\0');
        bool ok = o.fd >= 0 && (o.size == 0 || preadAll(o.fd, content.data(), content.size(), 0));
        if (ok && longerThan(o.fd, o.size)) ok = false;  // longer than it was
        if (o.fd >= 0) (void)syscall::Close(o.fd);
        if (!ok || dist::ObjectDigest(content) != o.digest) {
            corrupt.push_back(o.digest);
            out.missing.push_back(o.digest);
            continue;
        }
        out.objects.push_back(Object{o.digest, o.kind, std::move(content)});
    }
    std::lock_guard lock(mu_);
    for (const auto& d : corrupt) dropCorrupt(d);
    for (const auto& o : out.objects) {
        if (auto it = objects_.find(o.digest); it != objects_.end()) useObject(o.digest, it->second);
    }
    return out;
}

Result<std::unique_ptr<ObjectReader>> SharedStore::ReadObject(const Digest& digest) {
    int fd = -1;
    std::uint64_t size = 0;
    {
        std::lock_guard lock(mu_);
        auto it = objects_.find(digest);
        if (it == objects_.end()) return notFound(std::format("the store doesn't hold the object {}", ident::Hex(digest)));
        fd = openRead(objectPath(digest, it->second.kind));
        size = it->second.size;
    }
    // The whole content is checked before the first chunk is sent
    // (CACHE-002), in chunks, never all in memory.
    bool ok = fd >= 0;
    if (ok) {
        ident::Hasher h;
        std::string buf(MaxChunk, '\0');
        for (std::uint64_t off = 0; ok && off < size;) {
            std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), size - off));
            ok = preadAll(fd, buf.data(), n, off);
            h.Update(std::string_view(buf.data(), n));
            off += n;
        }
        if (ok && longerThan(fd, size)) ok = false;
        ok = ok && h.Final() == digest;
    }
    std::lock_guard lock(mu_);
    if (!ok) {
        if (fd >= 0) (void)syscall::Close(fd);
        dropCorrupt(digest);
        return notFound(std::format("the store doesn't hold the object {}", ident::Hex(digest)));
    }
    if (auto it = objects_.find(digest); it != objects_.end()) useObject(digest, it->second);
    return std::unique_ptr<ObjectReader>(new ObjectReader(fd, size));
}

}  // namespace jolt::cache
