#include "ident/index.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"

#include "files/sys.hpp"

#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <memory>
#include <unordered_map>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace syscall = gopp::syscall;

bool IndexOrder(std::string_view a, std::string_view b) {
    std::size_t n = std::min(a.size(), b.size());
    for (std::size_t k = 0; k < n; ++k) {
        unsigned char x = static_cast<unsigned char>(a[k]), y = static_cast<unsigned char>(b[k]);
        if (x == y) continue;
        // '/' ends an element: it sorts before every other byte.
        if (x == '/') return true;
        if (y == '/') return false;
        return x < y;
    }
    return a.size() < b.size();
}

namespace {

// ---- the file format

constexpr std::string_view magic = "JOLTIDX\n";
constexpr std::uint8_t flagExecutable = 1, flagUnverified = 2, flagUnreadable = 4;

void putU32(std::string& out, std::uint32_t v) {
    char b[4];
    for (int k = 0; k < 4; ++k) b[k] = static_cast<char>((v >> (8 * k)) & 0xff);
    out.append(b, 4);
}

void putU64(std::string& out, std::uint64_t v) {
    char b[8];
    for (int k = 0; k < 8; ++k) b[k] = static_cast<char>((v >> (8 * k)) & 0xff);
    out.append(b, 8);
}

void putEntry(std::string& out, const IndexEntry& e) {
    putU32(out, static_cast<std::uint32_t>(e.path.size()));
    out += e.path;
    out += static_cast<char>(e.type);
    out += static_cast<char>((e.executable ? flagExecutable : 0) | (e.unverified ? flagUnverified : 0) | (e.unreadable ? flagUnreadable : 0));
    putU64(out, e.size);
    putU64(out, static_cast<std::uint64_t>(e.mtime_ns));
    if (e.type == IndexType::symlink) {
        putU32(out, static_cast<std::uint32_t>(e.target.size()));
        out += e.target;
    } else {
        out.append(reinterpret_cast<const char*>(e.digest.data()), e.digest.size());
    }
}

class Reader {
public:
    explicit Reader(std::string_view b) : b_(b) {}
    bool Bytes(std::size_t n, std::string_view& out) {
        if (b_.size() - at_ < n) return false;
        out = b_.substr(at_, n);
        at_ += n;
        return true;
    }
    bool U8(std::uint8_t& v) {
        std::string_view s;
        if (!Bytes(1, s)) return false;
        v = static_cast<std::uint8_t>(s[0]);
        return true;
    }
    bool U32(std::uint32_t& v) {
        std::string_view s;
        if (!Bytes(4, s)) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) v |= static_cast<std::uint32_t>(static_cast<unsigned char>(s[k])) << (8 * k);
        return true;
    }
    bool U64(std::uint64_t& v) {
        std::string_view s;
        if (!Bytes(8, s)) return false;
        v = 0;
        for (int k = 0; k < 8; ++k) v |= static_cast<std::uint64_t>(static_cast<unsigned char>(s[k])) << (8 * k);
        return true;
    }
    std::size_t Left() const { return b_.size() - at_; }

private:
    std::string_view b_;
    std::size_t at_ = 0;
};

// A workspace path: relative, '/'-separated, without empty, "." or ".."
// elements.
bool validRelative(std::string_view p) {
    if (p.empty() || p.front() == '/' || p.back() == '/') return false;
    std::size_t at = 0;
    while (at <= p.size()) {
        std::size_t slash = p.find('/', at);
        std::string_view el = p.substr(at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
        if (el.empty() || el == "." || el == "..") return false;
        if (slash == std::string_view::npos) break;
        at = slash + 1;
    }
    return p.find('\0') == std::string_view::npos;
}

bool readEntry(Reader& r, bool outside, IndexEntry& e) {
    std::uint32_t len;
    std::string_view s;
    if (!r.U32(len) || !r.Bytes(len, s)) return false;
    e.path.assign(s);
    if (outside ? (e.path.empty() || e.path.front() != '/' || e.path.find('\0') != std::string::npos) : !validRelative(e.path)) return false;
    std::uint8_t type, flags;
    if (!r.U8(type) || !r.U8(flags)) return false;
    if (type < 1 || type > 3 || (flags & ~(flagExecutable | flagUnverified | flagUnreadable))) return false;
    e.type = static_cast<IndexType>(type);
    e.executable = flags & flagExecutable;
    e.unverified = flags & flagUnverified;
    e.unreadable = flags & flagUnreadable;
    std::uint64_t mtime;
    if (!r.U64(e.size) || !r.U64(mtime)) return false;
    e.mtime_ns = static_cast<std::int64_t>(mtime);
    if (e.type == IndexType::symlink) {
        if (!r.U32(len) || !r.Bytes(len, s)) return false;
        e.target.assign(s);
    } else {
        if (!r.Bytes(32, s)) return false;
        std::memcpy(e.digest.data(), s.data(), 32);
    }
    return true;
}

bool readSection(Reader& r, bool outside, std::vector<IndexEntry>& out) {
    std::uint64_t n;
    if (!r.U64(n)) return false;
    // An entry takes at least 4 + 1 + 1 + 8 + 8 + 4 bytes.
    if (n > r.Left() / 26) return false;
    out.resize(static_cast<std::size_t>(n));
    for (std::size_t k = 0; k < out.size(); ++k) {
        if (!readEntry(r, outside, out[k])) return false;
        if (k > 0 && !IndexOrder(out[k - 1].path, out[k].path)) return false;  // sorted, each path once
    }
    return true;
}

// ---- hashing

std::int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t mtimeOf(const files::Stat_t& st) { return st.Mtim.Nano(); }

bool isRegular(const files::Stat_t& st) { return (st.Mode & syscall::S_IFMT_) == syscall::S_IFREG_; }

// p without "." and ".." elements and doubled slashes, as
// std::filesystem::path::lexically_normal gave it: with a trailing slash
// where p ends with one, or with a "." or ".." that leaves one. The index
// file's name and the keys of files outside the workspace are made from it.
std::string normal(std::string_view p) {
    if (p.empty()) return {};
    std::string s = filepath::Clean(p).str();
    const bool trailing = p.ends_with('/') || p.ends_with("/.") || (p.ends_with("/..") && !s.ends_with(".."));
    if (trailing && s != "/" && s != ".") s += '/';
    return s;
}

// std::filesystem::absolute(p).lexically_normal(): p after the working
// directory unless it is absolute; p if there is none.
std::string absoluteNormal(const std::string& p) {
    if (filepath::IsAbs(p)) return normal(p);
    auto [wd, err] = filepath::Getwd();
    if (err) return normal(p);
    return normal(wd.str() + "/" + p);
}

constexpr std::int64_t racyNs = 2'000'000'000;

// Hashes the regular file at path, which the walk found with e's size and
// modification time, into e: its digest, or unreadable; unverified if it
// was modified less than 2 s before it was hashed or isn't as the walk
// found it. A link is followed only if follow is true.
void hashInto(const std::string& path, IndexEntry& e, bool follow = false) {
    e.unreadable = false;
    e.unverified = false;
    e.digest = Digest{};
    std::int64_t before = nowNs();
    // go++'s file calls: through io_uring, parking the fiber, where its
    // processor has other fibers to run, otherwise as blocking calls, which
    // hand the processor to another thread. The buffer is the call's own,
    // as another fiber of this thread may hash while this one is parked.
#if defined(_WIN32)
    // Through os::File on Windows, where a descriptor is a handle, and
    // where opening a file follows a link (the walk found it with Lstat).
    (void)follow;
    auto hash = [&] {
        auto [f, err] = os::Open(path);
        if (err) return false;
        Hasher h;
        const std::size_t size = static_cast<std::size_t>(std::min<std::uint64_t>(e.size + 1, 1 << 18));
        std::unique_ptr<gopp::byte[]> buf(new gopp::byte[size]);
        bool good = true;
        for (;;) {
            auto [n, rerr] = f->Read(std::span<gopp::byte>(buf.get(), size));
            if (n > 0) h.Update(std::string_view(reinterpret_cast<const char*>(buf.get()), static_cast<std::size_t>(n)));
            if (rerr == gopp::io::EOF_) break;
            if (rerr) {
                good = false;
                break;
            }
        }
        auto [fi, serr] = f->Stat();
        if (good && (serr || static_cast<std::uint64_t>(fi->Size()) != e.size || fi->ModTime().UnixNano() != e.mtime_ns)) e.unverified = true;
        (void)f->Close();
        if (good) e.digest = h.Final();
        return good;
    };
#else
    auto hash = [&] {
        auto [fd, err] = syscall::Open(path, syscall::O_RDONLY_ | syscall::O_CLOEXEC_ | (follow ? 0 : syscall::O_NOFOLLOW_), 0);
        if (err) return false;
        Hasher h;
        const std::size_t size = static_cast<std::size_t>(std::min<std::uint64_t>(e.size + 1, 1 << 18));
        std::unique_ptr<gopp::byte[]> buf(new gopp::byte[size]);
        bool good = true;
        for (;;) {
            auto [n, rerr] = syscall::Read(fd, std::span<gopp::byte>(buf.get(), size));
            if (rerr == syscall::EINTR_) continue;
            if (rerr) {
                good = false;
                break;
            }
            if (n == 0) break;
            h.Update(std::string_view(reinterpret_cast<const char*>(buf.get()), static_cast<std::size_t>(n)));
        }
        syscall::Stat_t st;
        if (good && (syscall::Fstat(fd, &st) || static_cast<std::uint64_t>(st.Size) != e.size || mtimeOf(st) != e.mtime_ns)) e.unverified = true;
        (void)syscall::Close(fd);
        if (good) e.digest = h.Final();
        return good;
    };
#endif
    bool ok = hash();
    if (!ok) {
        e.unreadable = true;
        e.unverified = true;
        return;
    }
    if (e.mtime_ns >= before - racyNs) e.unverified = true;
}

// ---- the Merkle tree, in contracts/cache.proto's TreeObject encoding as
// dist::Tree::Encode writes it: fields in number order, defaults omitted.

void putVarint(std::string& out, std::uint64_t v) {
    while (v >= 0x80) {
        out += static_cast<char>((v & 0x7f) | 0x80);
        v >>= 7;
    }
    out += static_cast<char>(v);
}

std::size_t varintSize(std::uint64_t v) {
    std::size_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        ++n;
    }
    return n;
}

// Appends one TreeObject.entries element.
void putTreeEntry(std::string& out, std::string_view name, int kind, const Digest* digest, std::uint64_t size, std::uint64_t objects,
                  std::string_view target) {
    std::size_t len = 1 + varintSize(name.size()) + name.size() + 2;  // name, kind
    if (digest) len += 2 + 32;
    if (size) len += 1 + varintSize(size);
    if (objects) len += 1 + varintSize(objects);
    if (!target.empty()) len += 1 + varintSize(target.size()) + target.size();
    out += '\x0a';
    putVarint(out, len);
    out += '\x0a';
    putVarint(out, name.size());
    out += name;
    out += '\x10';
    out += static_cast<char>(kind);
    if (digest) {
        out += '\x1a';
        out += '\x20';
        out.append(reinterpret_cast<const char*>(digest->data()), 32);
    }
    if (size) {
        out += '\x20';
        putVarint(out, size);
    }
    if (objects) {
        out += '\x28';
        putVarint(out, objects);
    }
    if (!target.empty()) {
        out += '\x32';
        putVarint(out, target.size());
        out += target;
    }
}

std::string_view nameOf(std::string_view path) {
    auto slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string_view parentOf(std::string_view path) {
    auto slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
}

// Computes each directory's digest and size into snap, which is sorted in
// IndexOrder with every directory before its entries, and returns the
// root's digest.
Digest merkle(std::vector<IndexEntry>& snap) {
    struct Frame {
        std::size_t index;  // of the directory's entry; npos for the root
        std::string buf;
        std::uint64_t size = 0;
        std::uint64_t objects = 1;
    };
    constexpr std::size_t npos = static_cast<std::size_t>(-1);
    std::vector<Frame> stack;
    stack.push_back(Frame{npos, {}, 0, 1});
    auto finish = [&]() -> Digest {
        Frame f = std::move(stack.back());
        stack.pop_back();
        Digest d = HashBytes(f.buf);
        if (f.index != npos) {
            IndexEntry& e = snap[f.index];
            e.digest = d;
            e.size = f.size;
            Frame& parent = stack.back();
            putTreeEntry(parent.buf, nameOf(e.path), 3, &d, f.size, f.objects, {});
            parent.size += f.size;
            parent.objects += f.objects;
        }
        return d;
    };
    for (std::size_t k = 0; k < snap.size(); ++k) {
        IndexEntry& e = snap[k];
        std::string_view parent = parentOf(e.path);
        while (stack.back().index != npos && snap[stack.back().index].path != parent) finish();
        if (e.type == IndexType::directory) {
            stack.push_back(Frame{k, {}, 0, 1});
            continue;
        }
        Frame& f = stack.back();
        if (e.type == IndexType::symlink) {
            putTreeEntry(f.buf, nameOf(e.path), 4, nullptr, 0, 0, e.target);
        } else {
            putTreeEntry(f.buf, nameOf(e.path), e.executable ? 2 : 1, &e.digest, e.size, 1, {});
            f.size += e.size;
            f.objects += 1;
        }
    }
    while (stack.size() > 1) finish();
    return finish();
}

}  // namespace

std::string EncodeIndex(const IndexContents& c) { return EncodeIndex(c.workspace, c.outside); }

std::string EncodeIndex(const std::vector<IndexEntry>& workspace, const std::vector<IndexEntry>& outside) {
    std::string out;
    std::size_t guess = 64;
    for (const auto* s : {&workspace, &outside}) {
        for (const auto& e : *s) guess += 60 + e.path.size() + e.target.size();
    }
    out.reserve(guess);
    out += magic;
    putU32(out, IndexFormatVersion);
    for (const auto* s : {&workspace, &outside}) {
        putU64(out, s->size());
        for (const auto& e : *s) putEntry(out, e);
    }
    Digest sum = HashBytes(out);
    out.append(reinterpret_cast<const char*>(sum.data()), sum.size());
    return out;
}

std::optional<IndexContents> DecodeIndex(std::string_view bytes) {
    if (bytes.size() < magic.size() + 4 + 16 + 32) return std::nullopt;
    std::string_view body = bytes.substr(0, bytes.size() - 32);
    Digest sum = HashBytes(body);
    if (std::memcmp(sum.data(), bytes.data() + body.size(), 32) != 0) return std::nullopt;
    Reader r(body);
    std::string_view m;
    std::uint32_t version;
    if (!r.Bytes(magic.size(), m) || m != magic || !r.U32(version) || version != IndexFormatVersion) return std::nullopt;
    IndexContents c;
    if (!readSection(r, false, c.workspace) || !readSection(r, true, c.outside) || r.Left() != 0) return std::nullopt;
    return c;
}

std::optional<IndexContents> ReadIndexFile(const std::string& file) {
    auto [bytes, err] = os::ReadFile(file);
    if (err) return std::nullopt;
    return DecodeIndex(gopp::asStringView(bytes));
}

std::string IndexFileOf(const std::string& cache_dir, const std::string& root) {
    return filepath::Join(cache_dir, "indexes", Hex(HashBytes(absoluteNormal(root)))).str();
}

std::string HostNoteFileOf(const std::string& cache_dir, const std::string& root) {
    return filepath::Join(cache_dir, "host", Hex(HashBytes(absoluteNormal(root)))).str();
}

WorkspaceIndex::WorkspaceIndex(std::string root, std::string file) : file_(std::move(file)) {
    root_ = absoluteNormal(root);
    std::string r = root_;
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    root_ = r;
    root_prefix_ = r == "/" ? r : r + "/";
}

void WorkspaceIndex::load() {
    if (loaded_) return;
    loaded_ = true;
    // Read with go++'s file calls; decoding a large index is long: as a
    // blocking call, which doesn't hold the fiber's processor (see
    // Complete).
    auto [bytes, err] = os::ReadFile(file_);
    if (err) return;
    auto c = gopp::runtime::blocking([&] { return DecodeIndex(gopp::asStringView(bytes)); });
    if (!c) return;
    old_.workspace = std::move(c->workspace);
    for (auto& e : c->outside) {
        std::string key = e.path;
        outside_.emplace(std::move(key), Outside{std::move(e), false});
    }
}

void WorkspaceIndex::ExpectWalk() {
    std::lock_guard lock(mu_);
    walk_ = true;
    completed_ = false;
    walk_start_ = std::chrono::steady_clock::now();
}

void WorkspaceIndex::AddListing(std::optional<IndexEntry> dir, std::vector<IndexEntry> entries) {
    std::sort(entries.begin(), entries.end(), [](const IndexEntry& a, const IndexEntry& b) { return IndexOrder(a.path, b.path); });
    std::lock_guard lock(mu_);
    listings_.emplace_back(std::move(dir), std::move(entries));
}

void WorkspaceIndex::AddUnlisted(std::string dir) {
    std::lock_guard lock(mu_);
    unlisted_new_.push_back(std::move(dir));
}

void WorkspaceIndex::WalkFailed() {
    std::lock_guard lock(mu_);
    walk_ok_ = false;
}

bool WorkspaceIndex::Completed() const {
    std::lock_guard lock(mu_);
    return completed_;
}

IndexStats WorkspaceIndex::Complete(IndexCpus* cpus) {
    std::vector<std::pair<std::optional<IndexEntry>, std::vector<IndexEntry>>> ls;
    std::vector<std::string> unlistedNew;
    {
        std::lock_guard lock(mu_);
        load();
        ls = std::move(listings_);
        listings_.clear();
        unlistedNew = std::move(unlisted_new_);
        unlisted_new_.clear();
    }

    // The work on the whole tree below, which takes long for a large
    // workspace and takes no lock, runs as blocking calls of the fiber
    // (gopp::runtime::blocking), so that it doesn't hold the fiber's
    // processor.
    std::vector<IndexEntry> snap;
    std::vector<std::size_t> work;
    std::vector<std::size_t> belowEnd;  // for List
    bool rootListed = false;
    std::unordered_map<std::string, std::vector<std::string>> unlisted;
    gopp::runtime::blocking([&] {
    // ---- the listings, in IndexOrder: each directory's entries after it.
    struct Node {
        std::vector<IndexEntry>* entries = nullptr;
        std::vector<IndexEntry> extra;  // directories its listing doesn't hold: an included workspace's root
        bool added = false;             // a directory without a listing, added to its parent
    };
    std::unordered_map<std::string, Node> nodes;
    std::size_t total = 0;
    for (auto& [dir, entries] : ls) {
        total += entries.size() + 1;
        Node& n = nodes[dir ? dir->path : std::string()];
        if (!n.entries) n.entries = &entries;
        else for (auto& e : entries) n.extra.push_back(std::move(e));
    }
    auto byPath = [](const IndexEntry& a, const IndexEntry& b) { return IndexOrder(a.path, b.path); };
    auto addChild = [&](auto& self, IndexEntry e) -> void {
        std::string parent(parentOf(e.path));
        Node& n = nodes[parent];
        if (n.entries && std::binary_search(n.entries->begin(), n.entries->end(), e, byPath)) return;
        for (const auto& x : n.extra) {
            if (x.path == e.path) return;
        }
        n.extra.push_back(std::move(e));
        if (!parent.empty() && !n.entries && !n.added) {
            n.added = true;
            IndexEntry d;
            d.path = parent;
            d.type = IndexType::directory;
            self(self, std::move(d));
        }
    };
    for (auto& [dir, entries] : ls) {
        if (dir) addChild(addChild, *dir);
    }
    for (auto& [path, n] : nodes) std::sort(n.extra.begin(), n.extra.end(), byPath);
    snap.reserve(total);
    auto emit = [&](auto& self, const std::string& key) -> void {
        auto it = nodes.find(key);
        if (it == nodes.end()) return;
        Node& n = it->second;
        static std::vector<IndexEntry> none;
        std::vector<IndexEntry>& a = n.entries ? *n.entries : none;
        std::vector<IndexEntry>& b = n.extra;
        std::size_t i = 0, j = 0;
        while (i < a.size() || j < b.size()) {
            IndexEntry* c;
            if (j == b.size() || (i < a.size() && !IndexOrder(b[j].path, a[i].path))) {
                if (j < b.size() && a[i].path == b[j].path) ++j;  // listed twice
                c = &a[i++];
            } else {
                c = &b[j++];
            }
            bool dir = c->type == IndexType::directory;
            std::string path = dir ? c->path : std::string();
            const std::size_t at = snap.size();
            snap.push_back(std::move(*c));
            belowEnd.push_back(0);
            if (dir) {
                self(self, path);
                // Listed by the walk, or only added for what is below it.
                if (auto sub = nodes.find(path); sub != nodes.end() && sub->second.entries) belowEnd[at] = snap.size();
            }
        }
    };
    emit(emit, "");
    if (auto top = nodes.find(""); top != nodes.end() && top->second.entries) rootListed = true;
    // The directories the walk didn't walk into, by parent; not those a
    // walk of their own listed.
    for (auto& d : unlistedNew) {
        if (auto it = nodes.find(d); it != nodes.end() && it->second.entries) continue;
        unlisted[std::string(parentOf(d))].push_back(std::move(d));
    }
    ls.clear();
    nodes.clear();

    // ---- merged with the loaded entries: a file keeps its digest if its
    // size and modification time are those it was hashed with, and it
    // wasn't modified within 2 s before (DIST-001).
    {
        const auto& old = old_.workspace;
        std::size_t o = 0;
        for (std::size_t k = 0; k < snap.size(); ++k) {
            IndexEntry& e = snap[k];
            while (o < old.size() && IndexOrder(old[o].path, e.path)) ++o;
            if (e.type != IndexType::file) continue;
            if (o < old.size() && old[o].path == e.path) {
                const IndexEntry& p = old[o];
                if (p.type == IndexType::file && p.size == e.size && p.mtime_ns == e.mtime_ns && !p.unverified && !p.unreadable) {
                    e.digest = p.digest;
                    continue;
                }
            }
            work.push_back(k);
        }
    }
    });

    // ---- hashing, in path order, on at least one thread and on one more
    // for each CPU free under the limits (ENGINE-005 rule 14).
    std::atomic<std::size_t> next{0};
    std::atomic<int> active{0}, most{0};
    gopp::sync::WaitGroup wg;
    int threads = 1;
    bool cpu0 = cpus && !work.empty() && cpus->TryTake();
    (void)cpu0;  // the first thread runs with or without a CPU
    auto hashOne = [&](std::size_t k) {
        int now = active.fetch_add(1) + 1;
        for (int m = most.load(); now > m && !most.compare_exchange_weak(m, now);) {
        }
        IndexEntry& e = snap[work[k]];
        hashInto(root_prefix_ + e.path, e);
        active.fetch_sub(1);
        if (hashed_fn_) hashed_fn_(e.path);
    };
    auto worker = [&] {
        for (std::size_t k; (k = next.fetch_add(1)) < work.size();) hashOne(k);
        wg.Done();
    };
    auto addThreads = [&] {
        if (!cpus) return;
        while (static_cast<std::size_t>(threads) < work.size() - std::min(work.size(), next.load()) && cpus->TryTake()) {
            ++threads;
            wg.Add(1);
            gopp::go(worker);
        }
    };
    addThreads();
    auto lastTry = std::chrono::steady_clock::now();
    for (std::size_t k; (k = next.fetch_add(1)) < work.size();) {
        hashOne(k);
        if (auto t = std::chrono::steady_clock::now(); t - lastTry > std::chrono::milliseconds(20)) {
            addThreads();
            lastTry = t;
        }
    }
    wg.Wait();
    if (cpus) cpus->GiveBack();

    // ---- the Merkle tree.
    Digest tree = gopp::runtime::blocking([&] { return merkle(snap); });

    IndexStats stats;
    stats.entries = snap.size();
    stats.hashed = work.size();
    stats.max_threads = most.load();
    bool changed = gopp::runtime::blocking([&] { return snap != old_.workspace; });
    // The snapshot's entries by path, for lookups without a lock. The
    // views stay valid: the entries don't move once snapshot_ holds them.
    std::unordered_map<std::string_view, std::size_t> byPath;
    gopp::runtime::blocking([&] {
        byPath.reserve(snap.size());
        for (std::size_t k = 0; k < snap.size(); ++k) byPath.emplace(snap[k].path, k);
    });
    {
        std::lock_guard lock(mu_);
        stats.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - walk_start_).count();
    }
    // Before any lookup reads the snapshot.
    debug(std::format("index: {} entries, {} hashed on at most {} threads, in {:.2f} s", stats.entries, stats.hashed, stats.max_threads,
                      stats.seconds));
    {
        std::lock_guard lock(mu_);
        if (walk_ok_) old_.workspace = {};  // replaced by the snapshot
        snapshot_ = std::move(snap);
        by_path_ = std::move(byPath);
        below_end_ = std::move(belowEnd);
        root_listed_ = rootListed;
        unlisted_ = std::move(unlisted);
        listable_ = walk_.load(std::memory_order_acquire) && walk_ok_;
        tree_ = tree;
        workspace_changed_ = changed;
        hashed_ = work.size();
        completed_ = true;
        ready_.store(true, std::memory_order_release);
        done_.Broadcast();
    }
    return stats;
}

void WorkspaceIndex::waitSnapshot() {
    if (ready_.load(std::memory_order_acquire)) return;
    std::unique_lock lock(mu_);
    while (!completed_) done_.Wait();
}

std::optional<std::string> WorkspaceIndex::relative(const std::string& p) const {
    // A path that is the root's followed by a workspace path is its own
    // normal form: no need to make it again.
    if (p.size() > root_prefix_.size() && p.starts_with(root_prefix_) && validRelative(std::string_view(p).substr(root_prefix_.size()))) {
        return p.substr(root_prefix_.size());
    }
    std::string s = absoluteNormal(p);
    if (!s.starts_with(root_prefix_) || s.size() == root_prefix_.size()) return std::nullopt;
    s.erase(0, root_prefix_.size());
    if (s.ends_with('/')) return std::nullopt;
    return s;
}

const IndexEntry* WorkspaceIndex::findLocked(std::string_view rel) const {
    auto it = by_path_.find(rel);
    return it == by_path_.end() ? nullptr : &snapshot_[it->second];
}

std::optional<IndexEntry> WorkspaceIndex::Find(std::string_view rel) {
    waitSnapshot();
    const IndexEntry* e = findLocked(rel);
    if (!e) return std::nullopt;
    return *e;
}

bool WorkspaceIndex::List(std::string_view rel, const std::function<void(std::string_view, IndexType)>& each) const {
    if (!ready_.load(std::memory_order_acquire) || !listable_) return false;
    std::size_t k = 0, end = snapshot_.size();
    if (rel.empty()) {
        if (!root_listed_) return false;
    } else {
        auto it = by_path_.find(rel);
        if (it == by_path_.end() || below_end_[it->second] == 0) return false;
        k = it->second + 1;
        end = below_end_[it->second];
    }
    const std::size_t skip = rel.empty() ? 0 : rel.size() + 1;
    while (k < end) {
        const IndexEntry& e = snapshot_[k];
        each(std::string_view(e.path).substr(skip), e.type);
        // Past what is below a directory. One the walk didn't list has only
        // the directories that lead to an included workspace below it.
        std::size_t next = k + 1;
        if (e.type == IndexType::directory) {
            if (below_end_[k] != 0) {
                next = below_end_[k];
            } else {
                while (next < end && snapshot_[next].path.size() > e.path.size() && snapshot_[next].path[e.path.size()] == '/' &&
                       std::string_view(snapshot_[next].path).starts_with(e.path)) {
                    ++next;
                }
            }
        }
        k = next;
    }
    if (auto it = unlisted_.find(std::string(rel)); it != unlisted_.end()) {
        for (const auto& d : it->second) {
            if (!by_path_.contains(std::string_view(d))) each(std::string_view(d).substr(skip), IndexType::directory);
        }
    }
    return true;
}

const IndexEntry* WorkspaceIndex::SnapshotFile(const std::string& p) {
    if (!walk_.load(std::memory_order_acquire)) return nullptr;
    // A path that is the root's followed by a workspace path, as relative
    // gives it, found without a copy of it.
    std::string_view view;
    std::optional<std::string> rel;
    if (p.size() > root_prefix_.size() && p.starts_with(root_prefix_) && validRelative(std::string_view(p).substr(root_prefix_.size()))) {
        view = std::string_view(p).substr(root_prefix_.size());
    } else {
        rel = relative(p);
        if (!rel) return nullptr;
        view = *rel;
    }
    waitSnapshot();
    const IndexEntry* e = findLocked(view);
    return e && e->type == IndexType::file ? e : nullptr;
}

std::optional<Digest> WorkspaceIndex::Hash(const std::string& p) {
    files::RecordFile(p);  // a workspace file jolt monitor watches (ENGINE-017)
    if (const IndexEntry* e = SnapshotFile(p)) {
        if (e->unreadable) return std::nullopt;
        return e->digest;
    }
    return hashOutside(absoluteNormal(p), p);
}

std::optional<Digest> WorkspaceIndex::hashOutside(const std::string& key, const std::string& p) {
    // A file outside the workspace is followed if it is a link, as the
    // programs that read it do. One stat, into a Stat_t on the stack.
    files::Stat_t st;
    if (files::Stat(p, &st) || !isRegular(st)) return HashFile(p);
    IndexEntry e;
    e.path = key;
    e.size = static_cast<std::uint64_t>(st.Size);
    e.mtime_ns = mtimeOf(st);
    e.executable = st.Mode & syscall::S_IXUSR_;
    {
        std::lock_guard lock(mu_);
        load();
        if (auto it = outside_.find(key); it != outside_.end()) {
            const IndexEntry& o = it->second.e;
            it->second.used = true;
            if (o.type == IndexType::file && o.size == e.size && o.mtime_ns == e.mtime_ns && !o.unverified && !o.unreadable) return o.digest;
        }
    }
    hashInto(p, e, /*follow=*/true);
    outside_hashed_.fetch_add(1);
    if (hashed_fn_) hashed_fn_(key);
    if (e.unreadable) return HashFile(p);  // not a file this index can open, as one behind a link
    Digest d = e.digest;
    std::lock_guard lock(mu_);
    auto [it, fresh] = outside_.try_emplace(key);
    if (fresh || !(it->second.e == e)) outside_changed_ = true;
    it->second = Outside{std::move(e), true};
    return d;
}

std::optional<std::string> WorkspaceIndex::Changed(const std::string& p) {
    if (!walk_.load(std::memory_order_acquire)) return std::nullopt;
    auto rel = relative(p);
    if (!rel) return std::nullopt;
    auto e = Find(*rel);
    if (!e || e->type != IndexType::file) return std::nullopt;
    files::Stat_t st;
    if (files::Lstat(p, &st) || !isRegular(st) || static_cast<std::uint64_t>(st.Size) != e->size || mtimeOf(st) != e->mtime_ns) {
        return std::format("{} changed during the build: its size or modification time isn't what it was when the build indexed the workspace", *rel);
    }
    return std::nullopt;
}

Digest WorkspaceIndex::Tree() {
    waitSnapshot();
    std::lock_guard lock(mu_);
    return tree_;
}

std::size_t WorkspaceIndex::Hashed() const {
    std::lock_guard lock(mu_);
    return hashed_ + outside_hashed_.load();
}

std::size_t WorkspaceIndex::OutsideHashed() const { return outside_hashed_.load(); }

void WorkspaceIndex::Save() {
    std::lock_guard lock(mu_);
    load();
    IndexContents c;
    bool changed = outside_changed_;
    // The workspace's entries are the snapshot's only if the walk listed
    // all of it; otherwise those the file had.
    const bool snapshot = walk_ && completed_ && walk_ok_;
    if (snapshot) changed = changed || workspace_changed_;
    // Files outside it that this invocation didn't look up stay while they
    // exist.
    c.outside.reserve(outside_.size());
    for (auto& [key, o] : outside_) {
        if (!o.used) {
            files::Stat_t st;
            if (files::Stat(key, &st)) {
                changed = true;
                continue;
            }
        }
        c.outside.push_back(o.e);
    }
    if (!changed) return;
    // std::map's order isn't IndexOrder.
    std::sort(c.outside.begin(), c.outside.end(), [](const IndexEntry& a, const IndexEntry& b) { return IndexOrder(a.path, b.path); });
    // From the snapshot itself, which lookups without the lock may read.
    std::string bytes = EncodeIndex(snapshot ? snapshot_ : old_.workspace, c.outside);

    (void)os::MkdirAll(filepath::Dir(file_), 0777);
    const std::string tmp = file_ + std::format(".{}.tmp", os::Getpid());
    if (!os::WriteFile(tmp, bytes, 0644)) {
        if (!os::Rename(tmp, file_)) {
            outside_changed_ = false;
            workspace_changed_ = false;
            return;
        }
    }
    (void)os::Remove(tmp);
}

}  // namespace jolt::ident
