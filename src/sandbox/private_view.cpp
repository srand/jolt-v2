#include "sandbox/private_view.hpp"

#include "files/paths.hpp"
#include "files/sys.hpp"
#include "util/files.hpp"
#include "util/text.hpp"

#include <gopp/crypto/sha1.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/gopp.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>
#if defined(__APPLE__)
#include <gopp/x/sys/unix.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <format>

namespace jolt::sandbox {

using namespace gopp;

namespace {

constexpr std::string_view fixedRoot = "/jolt";
constexpr std::string_view namePrefix = "jolt-job-";
constexpr std::string_view lockName = ".lock";

std::string errText(const gopp::error& err) { return err ? std::string(err->Error().view()) : std::string(); }
std::string joined(const std::string& a, std::string_view b) { return a + "/" + std::string(b); }
std::string dirOf(const std::string& p) { return p.substr(0, std::max<std::size_t>(p.rfind('/'), 1)); }
bool below(std::string_view p, std::string_view dir) { return p.size() > dir.size() && p.starts_with(dir) && p[dir.size()] == '/'; }

bool nameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.' || c == '+' || c == '~' || c == '@' || c == '%'; }

std::size_t replaceAll(std::string& s, std::string_view from, std::string_view to) {
    std::size_t n = 0;
    for (std::size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size(), ++n) s.replace(at, from.size(), to);
    return n;
}

// Whether an absolute path starts at the / at of text: not within a longer
// path, but after an option that takes it without a space, as -I does.
bool pathStarts(const std::string& text, std::size_t at) {
    std::size_t b = at;
    while (b > 0 && (nameChar(text[b - 1]) || text[b - 1] == '/')) --b;
    const std::string_view before = std::string_view(text).substr(b, at - b);
    if (before.empty() || before == "@") return true;
    for (std::string_view o : {"-I", "-L", "-F", "-B", "-T", "-o", "-isystem", "-iquote", "-idirafter", "-iframework", "-include", "-imacros"}) {
        if (before == o) return true;
    }
    return false;
}

// A copy of what is at from, at to, which doesn't exist: a clone where the
// file system can make one.
gopp::error copyTo(const std::string& from, const std::string& to) {
#if defined(__APPLE__)
    if (!gopp::unix::Clonefile(from, to, 0)) return nullptr;
    (void)os::RemoveAll(to);
#endif
    auto [fi, err] = os::Stat(from);
    if (err) return err;
    if (!fi->IsDir()) {
        // A program as large as Jolt's is worth no copy.
        if (fi->Size() > (64 << 20)) return os::Symlink(from, to);
        if (auto e = util::CopyFileTo(from, to, true)) return e;
        return os::Chtimes(to, {}, fi->ModTime());
    }
    if (auto e = os::Mkdir(to, 0777)) return e;
    auto [entries, rerr] = os::ReadDir(from);
    if (rerr) return rerr;
    for (const auto& e : entries) {
        const std::string name = e->Name().str(), f = joined(from, name), t = joined(to, name);
        if (e->Type() & os::ModeSymlink) {
            auto [target, lerr] = os::Readlink(f);
            if (lerr) return lerr;
            if (auto serr = os::Symlink(target, t)) return serr;
        } else if (e->IsDir() || e->Type().IsRegular()) {
            if (auto cerr = copyTo(f, t)) return cerr;
        }
    }
    return os::Chmod(to, fi->Mode().Perm() | 0700);
}

// Moves what is at from to to: renamed, or copied and removed on another
// file system.
gopp::error moveTo(const std::string& from, const std::string& to) {
    if (!os::Rename(from, to)) return nullptr;
    if (auto err = copyTo(from, to)) return err;
    return os::RemoveAll(from);
}

// Removes a tree, the directories in it that can't be written included.
void removeTree(const std::string& path) {
    if (!os::RemoveAll(path)) return;
    (void)filepath::WalkDir(path, [](std::string_view p, const ptr<fs::DirEntry>& d, gopp::error) -> gopp::error {
        if (d && d->IsDir()) (void)os::Chmod(p, 0700);
        return nullptr;
    });
    (void)os::RemoveAll(path);
}

// The private directories of processes that ended before they removed
// theirs, whose locks no process holds.
void reclaim(const std::string& parent) {
    auto [entries, err] = os::ReadDir(parent);
    for (const auto& e : entries) {
        const std::string name = e->Name().str();
        if (!e->IsDir() || !name.starts_with(namePrefix) || name.size() != namePrefix.size() + PrivateIdSize) continue;
        const std::string dir = joined(parent, name);
        auto [f, oerr] = os::OpenFile(joined(dir, lockName), os::O_RDWR_, 0);
        if (oerr) continue;  // another user's, or being made
        if (!files::Flock(*f, files::LOCK_EX | files::LOCK_NB)) removeTree(dir);
        (void)f->Close();
    }
}

// ---- Mach-O

constexpr std::uint32_t magicFat = 0xcafebabe, magicFat64 = 0xcafebabf, magic64 = 0xfeedfacf;
constexpr std::uint32_t lcUuid = 0x1b, lcCodeSignature = 0x1d;
constexpr std::uint32_t csSuperBlob = 0xfade0cc0, csCodeDirectory = 0xfade0c02;

std::uint32_t u8at(const std::string& s, std::size_t at) { return static_cast<unsigned char>(s[at]); }
std::uint32_t le32(const std::string& s, std::size_t at) { return u8at(s, at) | u8at(s, at + 1) << 8 | u8at(s, at + 2) << 16 | u8at(s, at + 3) << 24; }
std::uint32_t be32(const std::string& s, std::size_t at) { return u8at(s, at) << 24 | u8at(s, at + 1) << 16 | u8at(s, at + 2) << 8 | u8at(s, at + 3); }
std::uint64_t be64(const std::string& s, std::size_t at) { return std::uint64_t(be32(s, at)) << 32 | be32(s, at + 4); }

template <std::size_t N>
std::string bytesOf(const std::array<byte, N>& a) {
    return std::string(reinterpret_cast<const char*>(a.data()), a.size());
}

// The page hashes of the code directory at cd of the image at.
void renewDirectory(std::string& s, std::size_t at, std::size_t size, std::size_t cd, std::size_t end) {
    if (cd + 44 > end) return;
    const std::uint32_t version = be32(s, cd + 8), hashes = be32(s, cd + 16), slots = be32(s, cd + 28);
    std::uint64_t limit = be32(s, cd + 32);
    const std::uint32_t hashSize = u8at(s, cd + 36), type = u8at(s, cd + 37), pageBits = u8at(s, cd + 39);
    if (version >= 0x20400 && cd + 64 <= end && be64(s, cd + 56) != 0) limit = be64(s, cd + 56);
    if (limit > size || pageBits > 30 || cd + hashes + std::uint64_t(slots) * hashSize > end) return;
    if (!((type == 1 && hashSize == 20) || (type == 2 && hashSize == 32) || (type == 3 && hashSize == 20))) return;
    const std::uint64_t page = pageBits ? std::uint64_t(1) << pageBits : std::max<std::uint64_t>(limit, 1);
    for (std::uint32_t k = 0; k < slots && k * page < limit; ++k) {
        const std::string_view data = std::string_view(s).substr(at + k * page, std::min(page, limit - k * page));
        const std::string h = type == 1 ? bytesOf(sha1::Sum(data)) : bytesOf(sha256::Sum256(data));
        s.replace(cd + hashes + std::size_t(k) * hashSize, hashSize, h, 0, hashSize);
    }
}

void renewImage(std::string& s, std::size_t at, std::size_t size, bool new_uuid) {
    if (size < 32 || at + size > s.size() || le32(s, at) != magic64) return;
    const std::uint32_t ncmds = le32(s, at + 16), cmds = le32(s, at + 20);
    if (std::uint64_t(cmds) + 32 > size) return;
    std::size_t uuid = 0, sig = 0, sigSize = 0;
    for (std::size_t k = 0, c = at + 32; k < ncmds && c + 8 <= at + 32 + cmds; ++k) {
        const std::uint32_t cmd = le32(s, c), len = le32(s, c + 4);
        if (len < 8 || c + len > at + 32 + cmds) break;
        if (cmd == lcUuid && len >= 24) uuid = c + 8;
        if (cmd == lcCodeSignature && len >= 16) sig = le32(s, c + 8), sigSize = le32(s, c + 12);
        c += len;
    }
    if (std::uint64_t(sig) + sigSize > size) sig = 0;
    if (new_uuid && uuid) {
        s.replace(uuid, 16, 16, '\0');
        std::string h = bytesOf(sha256::Sum256(std::string_view(s).substr(at, sig ? sig : size))).substr(0, 16);
        // A name-based UUID's version and variant (RFC 4122).
        h[6] = static_cast<char>((h[6] & 0x0f) | 0x50);
        h[8] = static_cast<char>((h[8] & 0x3f) | 0x80);
        s.replace(uuid, 16, h);
    }
    if (!sig || sigSize < 12 || be32(s, at + sig) != csSuperBlob) return;
    const std::size_t blob = at + sig, end = blob + sigSize;
    const std::uint32_t count = be32(s, blob + 8);
    for (std::uint64_t k = 0; k < count && blob + 12 + 8 * k + 8 <= end; ++k) {
        const std::size_t b = blob + be32(s, blob + 12 + 8 * k + 4);
        if (b + 8 > end || be32(s, b) != csCodeDirectory) continue;
        renewDirectory(s, at, size, b, end);
    }
}

}  // namespace

std::string PrivateName(std::string_view id) { return std::string(namePrefix) + std::string(id); }

const std::string& SharedPrivateName() {
    static const std::string name = PrivateName(std::string(PrivateIdSize, '0'));
    return name;
}

std::string FixedPaths(std::string text) {
    static const std::string dir = joined(std::string(PrivateParent), SharedPrivateName());
    replaceAll(text, dir, fixedRoot);
    return text;
}

std::string SharedPaths(const std::string& text, const std::vector<std::string>& places) {
    return PrivatePaths(text, places, joined(std::string(PrivateParent), SharedPrivateName()));
}

std::string PrivatePaths(const std::string& text, const std::vector<std::string>& places, const std::string& dir) {
    std::string out;
    std::size_t done = 0;
    for (std::size_t at = 0; (at = text.find(fixedRoot, at)) != std::string::npos;) {
        const std::string_view rest = std::string_view(text).substr(at);
        auto ends = [&](std::size_t n) { return rest.size() == n || !nameChar(rest[n]); };
        std::size_t n = fixedRoot.size();
        while (n < rest.size() && (nameChar(rest[n]) || rest[n] == '/')) ++n;
        std::string_view path = rest.substr(0, n);
        while (path.ends_with('/')) path.remove_suffix(1);
        const bool shown = path.size() > fixedRoot.size() && std::any_of(places.begin(), places.end(), [&](const std::string& p) {
            return (rest.starts_with(p) && ends(p.size())) || below(p, path);
        });
        if (shown && pathStarts(text, at)) {
            out.append(text, done, at - done);
            out += dir;
            done = at + fixedRoot.size();
        }
        at += fixedRoot.size();
    }
    out.append(text, done);
    return out;
}

void RenewMachO(std::string& s, bool new_uuid) {
    if (s.size() < 32) return;
    if (const std::uint32_t magic = be32(s, 0); magic == magicFat || magic == magicFat64) {
        const std::uint32_t n = be32(s, 4);
        const std::size_t entry = magic == magicFat ? 20 : 32;
        // A Java class file has the same magic; see ident/macho.cpp.
        if (n == 0 || n > 30 || 8 + n * entry > s.size()) return;
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::size_t a = 8 + k * entry;
            const std::uint64_t off = magic == magicFat ? be32(s, a + 8) : be64(s, a + 8), size = magic == magicFat ? be32(s, a + 12) : be64(s, a + 16);
            if (off < s.size() && size <= s.size() - off) renewImage(s, off, size, new_uuid);
        }
        return;
    }
    renewImage(s, 0, s.size(), new_uuid);
}

std::optional<std::string> ReplaceName(const std::string& path, const std::string& from, const std::string& to, bool new_uuid) {
    auto failed = [&](const gopp::error& err) { return std::format("{}: can't replace the private directory's name: {}", path, errText(err)); };
    auto [fi, err] = os::Lstat(path);
    if (err) return failed(err);
    if (fi->Mode() & os::ModeSymlink) {
        auto [target, lerr] = os::Readlink(path);
        if (lerr) return failed(lerr);
        std::string t = target.str();
        if (!replaceAll(t, from, to)) return std::nullopt;
        if (auto e = os::Remove(path)) return failed(e);
        if (auto e = os::Symlink(t, path)) return failed(e);
        return std::nullopt;
    }
    if (fi->IsDir()) {
        const auto perm = fi->Mode().Perm();
        if ((perm & 0700) != 0700) (void)os::Chmod(path, perm | 0700);
        auto [entries, rerr] = os::ReadDir(path);
        if (rerr) return failed(rerr);
        for (const auto& e : entries) {
            std::string name = e->Name().str();
            if (auto why = ReplaceName(joined(path, name), from, to, new_uuid)) return why;
            const std::string old = name;
            if (!replaceAll(name, from, to)) continue;
            if (auto e2 = os::Rename(joined(path, old), joined(path, name))) return failed(e2);
        }
        if ((perm & 0700) != 0700) (void)os::Chmod(path, perm);
        return std::nullopt;
    }
    if (!fi->Mode().IsRegular() || fi->Size() < static_cast<std::int64_t>(from.size())) return std::nullopt;
    auto [data, rerr] = os::ReadFile(path);
    if (rerr) return failed(rerr);
    if (asStringView(data).find(from) == std::string_view::npos) return std::nullopt;
    std::string content(asStringView(data));
    replaceAll(content, from, to);
    RenewMachO(content, new_uuid);
    // A new file: macOS keeps what it knew of a program's signature with
    // the file it was.
    const std::string tmp = path + ".jolt-" + util::RandomSuffix();
    gopp::error werr = os::WriteFile(tmp, std::string_view(content), 0600);
    if (!werr) werr = os::Chtimes(tmp, fi->ModTime(), fi->ModTime());
    if (!werr) werr = os::Chmod(tmp, fi->Mode().Perm());
    if (!werr) werr = os::Rename(tmp, path);
    if (werr) {
        (void)os::Remove(tmp);
        return failed(werr);
    }
    return std::nullopt;
}

std::string PrivateOutput::Write(std::string_view data) {
    std::string s = std::exchange(held_, {}) + std::string(data);
    replaceAll(s, dir_, fixedRoot);
    for (std::size_t n = std::min(s.size(), dir_.size() - 1); n > 0; --n) {
        if (!std::string_view(dir_).starts_with(std::string_view(s).substr(s.size() - n))) continue;
        held_ = s.substr(s.size() - n);
        s.resize(s.size() - n);
        break;
    }
    return s;
}

std::string PrivateOutput::Close() { return std::exchange(held_, {}); }

bool PrivateView::Needed(const Spec& spec) {
    return std::any_of(spec.mounts.begin(), spec.mounts.end(), [](const Mount& m) { return !m.at.empty() && m.at != m.path && below(m.at, fixedRoot); });
}

gopp::error PrivateView::linkTo(const std::string& from, const std::string& to) {
    // One that something else is shown in is a directory of its own, whose
    // entries are links: through a link, that would be placed in from.
    if (!util::IsDirectory(from) || std::none_of(at_.begin(), at_.end(), [&](const std::string& p) { return below(p, to); })) return os::Symlink(from, to);
    if (auto err = os::MkdirAll(to, 0777)) return err;
    auto [entries, rerr] = os::ReadDir(from);
    if (rerr) return rerr;
    for (const auto& e : entries) {
        const std::string name = e->Name().str(), t = joined(to, name);
        if (std::find(at_.begin(), at_.end(), t) != at_.end()) continue;
        if (auto err = linkTo(joined(from, name), t)) return err;
    }
    return nullptr;
}

std::optional<std::string> PrivateView::place(const Mount& m, const std::string& to) {
    auto failed = [&](const gopp::error& err) { return std::format("{}: can't show it to the job at {}: {}", m.path, m.at, errText(err)); };
    if (auto err = os::MkdirAll(dirOf(to), 0777)) return failed(err);
    auto [there, terr] = os::Lstat(to);
    if (m.writable) {
        if (!terr) removeTree(to);
        if (auto err = moveTo(m.path, to)) return failed(err);
        moved_.push_back({m.path, to});
        return ReplaceName(to, SharedPrivateName(), name_, false);
    }
    // A directory shown within one that is there already, whose files it has.
    if (!terr && there->IsDir() && util::IsDirectory(m.path)) return std::nullopt;
    if (!terr) {
        if (auto err = os::Remove(to)) return failed(err);
    }
    if (std::any_of(moved_.begin(), moved_.end(), [&](const Moved& w) { return below(to, w.to); })) placed_.push_back(to);
    if (m.link) {
        if (auto err = linkTo(m.path, to)) return failed(err);
        return std::nullopt;
    }
    if (auto err = copyTo(m.path, to)) return failed(err);
    if (auto [fi, err] = os::Lstat(to); !err && (fi->Mode() & os::ModeSymlink)) return std::nullopt;
    return ReplaceName(to, SharedPrivateName(), name_, false);
}

std::variant<std::unique_ptr<PrivateView>, std::string> PrivateView::Make(const Spec& spec, const std::string& parent) {
    static gopp::sync::Once once;
    once.Do([&] { reclaim(parent); });
    std::unique_ptr<PrivateView> v(new PrivateView);
    v->spec_ = spec;
    gopp::error err;
    for (int tries = 0; tries < 10; ++tries) {
        v->name_ = PrivateName(util::RandomSuffix().substr(0, PrivateIdSize));
        v->dir_ = joined(parent, v->name_);
        err = os::Mkdir(v->dir_, 0700);  // the user's own: the parent is everyone's
        if (!err) break;
    }
    if (err) {
        const std::string why = std::format("{}: can't make the job's private directory: {}", v->dir_, errText(err));
        v->closed_ = true;
        return why;
    }
    if (auto [f, lerr] = os::OpenFile(joined(v->dir_, lockName), os::O_RDWR_ | os::O_CREATE_, 0600); !lerr) {
        (void)files::Flock(*f, files::LOCK_EX | files::LOCK_NB);
        v->lock_ = f;
    }

    std::vector<std::string> places;
    std::vector<Mount> shown;
    for (auto& m : v->spec_.mounts) {
        if (m.at.empty() || m.at == m.path || !below(m.at, fixedRoot)) continue;
        places.push_back(m.at);
        shown.push_back(m);
        m.path = v->dir_ + m.at.substr(fixedRoot.size());
        m.at.clear();
    }
    for (const auto& p : places) v->at_.push_back(v->dir_ + p.substr(fixedRoot.size()));
    // What is shown within another after it.
    std::stable_sort(shown.begin(), shown.end(), [](const Mount& a, const Mount& b) { return std::ranges::count(a.at, '/') < std::ranges::count(b.at, '/'); });
    for (const auto& m : shown) {
        if (auto why = v->place(m, v->dir_ + m.at.substr(fixedRoot.size()))) return *why;
        // Read where it is, through its link.
        if (m.link) v->spec_.mounts.push_back(Mount{m.path});
    }
    // The files Jolt wrote for it.
    if (!v->spec_.tmp.empty() && util::IsDirectory(v->spec_.tmp)) {
        if (auto why = ReplaceName(v->spec_.tmp, SharedPrivateName(), v->name_, false)) return *why;
    }
    auto text = [&](std::string& s) {
        s = PrivatePaths(s, places, v->dir_);
        replaceAll(s, SharedPrivateName(), v->name_);
    };
    for (auto& a : v->spec_.argv) text(a);
    for (auto& [_, value] : v->spec_.env) text(value);
    text(v->spec_.cwd);
    return v;
}

std::optional<std::string> PrivateView::Close() {
    if (closed_) return std::nullopt;
    closed_ = true;
    std::optional<std::string> why;
    for (const auto& p : placed_) (void)os::RemoveAll(p);
    if (!spec_.tmp.empty() && util::IsDirectory(spec_.tmp)) why = ReplaceName(spec_.tmp, name_, SharedPrivateName(), true);
    // Its other directories, which hold what it was moved out of.
    for (const auto& m : spec_.mounts) {
        if (why || !m.writable || below(m.path, dir_)) continue;
        if (auto [fi, err] = os::Lstat(m.path); !err && (fi->IsDir() || fi->Mode().IsRegular())) why = ReplaceName(m.path, name_, SharedPrivateName(), true);
    }
    for (auto it = moved_.rbegin(); it != moved_.rend(); ++it) {
        if (auto e = ReplaceName(it->to, name_, SharedPrivateName(), true); e && !why) why = e;
        if (auto err = moveTo(it->to, it->from); err && !why) why = std::format("{}: can't be moved back: {}", it->from, errText(err));
    }
    if (lock_) (void)lock_->Close();
    removeTree(dir_);
    return why;
}

PrivateView::~PrivateView() { (void)Close(); }

}  // namespace jolt::sandbox
