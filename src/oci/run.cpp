#include "oci/run.hpp"
#include "files/paths.hpp"

#include <gopp/archive/tar.hpp>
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
#include <charconv>
#include <format>
#include <map>
#include <utility>

namespace jolt::oci {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
#if !defined(_WIN32)
namespace unix = gopp::unix;
#endif
namespace syscall = gopp::syscall;

namespace {

std::string readText(const std::string& p, bool* ok = nullptr) {
    auto [b, err] = gos::ReadFile(p);
    if (ok) *ok = !err;
    if (err) return {};
    return std::string(gopp::asStringView(b));
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < text.size();) {
        std::size_t nl = text.find('\n', k);
        if (nl == std::string::npos) nl = text.size();
        out.push_back(text.substr(k, nl - k));
        k = nl + 1;
    }
    return out;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k <= s.size();) {
        std::size_t at = s.find(sep, k);
        if (at == std::string::npos) at = s.size();
        out.push_back(s.substr(k, at - k));
        k = at + 1;
    }
    return out;
}

std::optional<long> number(const std::string& s) {
    long v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

// An executable regular file named prog in a directory of path.
std::string onPath(const std::string& path, const std::string& prog) {
    for (const auto& dir : split(path, ':')) {
        if (dir.empty()) continue;
        std::string p = filepath::Join(dir, prog).str();
        auto [fi, err] = gos::Stat(p);
        if (!err && fi->Mode().IsRegular() && (static_cast<gopp::uint32>(fi->Mode().Perm()) & 0111)) return p;
    }
    return {};
}

// The ELF header of a platform's executables: class, data, e_machine.
struct ElfOf {
    const char* arch;
    int elfClass;  // 1 32-bit, 2 64-bit
    int data;      // 1 little-endian, 2 big-endian
    int machine;
};
constexpr std::array<ElfOf, 9> elfs = {{
    {"amd64", 2, 1, 62},
    {"arm64", 2, 1, 183},
    {"386", 1, 1, 3},
    {"arm", 1, 1, 40},
    {"ppc64le", 2, 1, 21},
    {"s390x", 2, 2, 22},
    {"riscv64", 2, 1, 243},
    {"mips64le", 2, 1, 8},
    {"loong64", 2, 1, 258},
}};

std::array<unsigned char, 20> elfHeader(const ElfOf& e) {
    std::array<unsigned char, 20> h{};
    h[0] = 0x7f;
    h[1] = 'E';
    h[2] = 'L';
    h[3] = 'F';
    h[4] = static_cast<unsigned char>(e.elfClass);
    h[5] = static_cast<unsigned char>(e.data);
    h[6] = 1;
    auto put16 = [&](std::size_t at, int v) {
        unsigned char lo = static_cast<unsigned char>(v & 0xff), hi = static_cast<unsigned char>((v >> 8) & 0xff);
        if (e.data == 1) {
            h[at] = lo;
            h[at + 1] = hi;
        } else {
            h[at] = hi;
            h[at + 1] = lo;
        }
    };
    put16(16, 2);  // ET_EXEC
    put16(18, e.machine);
    return h;
}

std::optional<std::vector<unsigned char>> hexBytes(const std::string& s) {
    if (s.size() % 2) return std::nullopt;
    std::vector<unsigned char> out;
    for (std::size_t k = 0; k < s.size(); k += 2) {
        unsigned v = 0;
        auto [p, ec] = std::from_chars(s.data() + k, s.data() + k + 2, v, 16);
        if (ec != std::errc() || p != s.data() + k + 2) return std::nullopt;
        out.push_back(static_cast<unsigned char>(v));
    }
    return out;
}

}  // namespace

std::string UserName(unsigned uid) {
    for (const auto& line : lines(readText("/etc/passwd"))) {
        auto f = split(line, ':');
        if (f.size() >= 3 && number(f[2]) == static_cast<long>(uid)) return f[0];
    }
    return {};
}

RunSupport CheckRunSupport(const std::string& path, const std::string& subuidFile, const std::string& subgidFile, const std::string& user,
                           unsigned uid) {
    RunSupport r;
    r.newuidmap = onPath(path, "newuidmap");
    r.newgidmap = onPath(path, "newgidmap");
    std::vector<std::string> missing;
    if (r.newuidmap.empty()) missing.push_back("newuidmap isn't on the PATH");
    if (r.newgidmap.empty()) missing.push_back("newgidmap isn't on the PATH");
    const std::string who = user.empty() ? std::format("the user with uid {}", uid) : std::format("the user {} (uid {})", user, uid);
    auto range = [&](const std::string& file, long* start) {
        bool ok = false;
        std::string text = readText(file, &ok);
        if (!ok) {
            missing.push_back(std::format("{} can't be read", file));
            return;
        }
        for (const auto& line : lines(text)) {
            auto f = split(line, ':');
            if (f.size() != 3) continue;
            if (f[0] != user && number(f[0]) != static_cast<long>(uid)) continue;
            auto first = number(f[1]);
            auto count = number(f[2]);
            if (first && count && *count >= 65536) {
                *start = *first;
                return;
            }
        }
        missing.push_back(std::format("{} gives {} no range of at least 65536 ids", file, who));
    };
    range(subuidFile, &r.subuid);
    range(subgidFile, &r.subgid);
    if (!missing.empty()) {
        std::string text;
        for (const auto& m : missing) text += (text.empty() ? "" : "; ") + m;
        r.missing = text;
    }
    return r;
}

std::string MachinePlatform() {
#if defined(_WIN32)
    return "windows/amd64";
#elif defined(__x86_64__)
    return "linux/amd64";
#elif defined(__aarch64__)
    return "linux/arm64";
#else
    return "linux/unknown";
#endif
}

std::vector<std::string> EmulatedPlatforms(const std::string& dir) {
    std::set<std::string> out;
    auto [entries, err] = gos::ReadDir(dir);
    if (err) return {};
    for (const auto& e : entries) {
        const std::string name = e->Name().str();
        if (name == "register" || name == "status") continue;
        bool enabled = false, fixed = false;
        long offset = 0;
        std::optional<std::vector<unsigned char>> magic, mask;
        for (const auto& line : lines(readText(filepath::Join(dir, name).str()))) {
            if (line == "enabled") enabled = true;
            else if (line.starts_with("flags:")) fixed = line.find('F', 6) != std::string::npos;
            else if (line.starts_with("offset ")) offset = number(line.substr(7)).value_or(-1);
            else if (line.starts_with("magic ")) magic = hexBytes(line.substr(6));
            else if (line.starts_with("mask ")) mask = hexBytes(line.substr(5));
        }
        if (!enabled || !fixed || offset != 0 || !magic || magic->empty() || magic->size() > 20) continue;
        for (const auto& elf : elfs) {
            auto h = elfHeader(elf);
            bool match = true;
            for (std::size_t k = 0; k < magic->size() && match; ++k) {
                unsigned char m = mask && k < mask->size() ? (*mask)[k] : 0xff;
                match = (h[k] & m) == ((*magic)[k] & m);
            }
            if (match) out.insert(std::string("linux/") + elf.arch);
        }
    }
    out.erase(MachinePlatform());
    return std::vector<std::string>(out.begin(), out.end());
}

bool RunsPlatform(const std::string& platform, const std::string& dir) {
    auto parts = split(platform, '/');
    if (parts.size() < 2) return false;
    std::string p = parts[0] + "/" + parts[1];
    if (p == MachinePlatform()) return true;
    auto e = EmulatedPlatforms(dir);
    return std::find(e.begin(), e.end(), p) != e.end();
}

#if defined(_WIN32)

// A RUN step's overlay is Linux's (DOCKER-004, ADR-0022): there is no upper
// directory to write on Windows.
std::optional<std::string> WriteUpperLayer(const std::string&, const std::string&, int, const std::set<std::string>&) {
    return std::string("a Dockerfile RUN step's layer can only be written on Linux");
}

#else

namespace {

struct UpperEntry {
    std::string path;  // relative to upper
    syscall::Stat_t st;
    bool whiteout = false;
    bool opaque = false;
};

bool xattrIs(const std::string& path, const char* name, char value) {
    std::array<gopp::byte, 8> buf{};
    auto [n, err] = unix::Lgetxattr(path, name, buf);
    return !err && n >= 1 && static_cast<char>(buf[0]) == value;
}

bool hasXattr(const std::string& path, const char* name) {
    auto [n, err] = unix::Lgetxattr(path, name, {});
    return !err && n >= 0;
}

void walkUpper(const std::string& upper, const std::string& rel, std::vector<UpperEntry>& out) {
    const std::string dir = rel.empty() ? upper : filepath::Join(upper, rel).str();
    auto [entries, err] = gos::ReadDir(dir);
    if (err) return;
    for (const auto& e : entries) {
        UpperEntry u;
        u.path = rel.empty() ? e->Name().str() : rel + "/" + e->Name().str();
        const std::string p = filepath::Join(upper, u.path).str();
        if (syscall::Lstat(p, &u.st)) continue;
        const gopp::uint32 type = u.st.Mode & syscall::S_IFMT_;
        if (type == syscall::S_IFCHR_ && u.st.Rdev == 0) u.whiteout = true;
        if (type == syscall::S_IFREG_ && u.st.Size == 0 && hasXattr(p, "user.overlay.whiteout")) u.whiteout = true;
        if (type == syscall::S_IFDIR_) u.opaque = xattrIs(p, "user.overlay.opaque", 'y') || xattrIs(p, "trusted.overlay.opaque", 'y');
        out.push_back(u);
        if (type == syscall::S_IFDIR_) walkUpper(upper, u.path, out);
    }
}

}  // namespace

std::optional<std::string> WriteUpperLayer(const std::string& upper, const std::string& file, int owners, const std::set<std::string>& made) {
    namespace tar = gopp::tar;
    std::vector<UpperEntry> entries;
    walkUpper(upper, "", entries);
    std::sort(entries.begin(), entries.end(), [](const UpperEntry& a, const UpperEntry& b) { return a.path < b.path; });
    // The mount points the sandbox made, deepest first: left out unless the
    // command put something else below them.
    std::set<std::string> left;
    std::vector<std::string> byDepth(made.begin(), made.end());
    std::sort(byDepth.begin(), byDepth.end(), [](const std::string& a, const std::string& b) {
        return std::count(a.begin(), a.end(), '/') > std::count(b.begin(), b.end(), '/');
    });
    for (const auto& m : byDepth) {
        auto it = std::find_if(entries.begin(), entries.end(), [&](const UpperEntry& e) { return e.path == m; });
        if (it == entries.end()) continue;
        bool only = true;
        for (const auto& e : entries) {
            if (e.path.starts_with(m + "/") && !left.contains(e.path)) only = false;
        }
        if ((it->st.Mode & syscall::S_IFMT_) != syscall::S_IFDIR_ || only) left.insert(m);
    }
    auto [f, cerr] = gos::Create(file);
    if (cerr) return std::format("can't write {}: {}", file, cerr.Error().str());
    auto tw = tar::NewWriter(f);
    auto id = [&](gopp::uint32 v) -> gopp::int64 { return static_cast<long>(v) >= owners ? static_cast<gopp::int64>(v) - owners : 0; };
    std::map<std::pair<gopp::uint64, gopp::uint64>, std::string> links;
    std::vector<std::pair<std::string, const UpperEntry*>> named;
    for (const auto& e : entries) {
        if (left.contains(e.path)) continue;
        if (e.whiteout) {
            std::string dir = filepath::Dir(e.path).str();
            named.emplace_back((dir == "." ? std::string() : dir + "/") + ".wh." + filepath::Base(e.path).str(), &e);
            continue;
        }
        named.emplace_back(e.path, &e);
        if (e.opaque) named.emplace_back(e.path + "/.wh..wh..opq", nullptr);
    }
    std::sort(named.begin(), named.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [name, e] : named) {
        tar::Header h;
        h.Name = gopp::string(name);
        h.ModTime = gopp::time::Unix(0, 0);
        h.Format = tar::FormatPAX;
        if (!e || e->whiteout) {
            h.Typeflag = tar::TypeReg;
            h.Mode = 0;
            if (auto we = tw->WriteHeader(h)) return std::format("can't write {} in a layer: {}", name, we.Error().str());
            continue;
        }
        const std::string p = filepath::Join(upper, e->path).str();
        const gopp::uint32 type = e->st.Mode & syscall::S_IFMT_;
        h.Mode = e->st.Mode & 07777;
        h.Uid = id(e->st.Uid);
        h.Gid = id(e->st.Gid);
        bool content = false;
        if (type == syscall::S_IFDIR_) {
            h.Typeflag = tar::TypeDir;
            h.Name = gopp::string(name + "/");
        } else if (type == syscall::S_IFLNK_) {
            h.Typeflag = tar::TypeSymlink;
            auto [target, rerr] = filepath::Readlink(p);
            if (rerr) return std::format("can't read the link {}: {}", e->path, rerr.Error().str());
            h.Linkname = target;
        } else if (type == syscall::S_IFIFO_) {
            h.Typeflag = tar::TypeFifo;
        } else if (type == syscall::S_IFREG_) {
            auto key = std::pair{e->st.Dev, e->st.Ino};
            if (auto it = links.find(key); e->st.Nlink > 1 && it != links.end()) {
                h.Typeflag = tar::TypeLink;
                h.Linkname = gopp::string(it->second);
            } else {
                if (e->st.Nlink > 1) links[key] = e->path;
                h.Typeflag = tar::TypeReg;
                h.Size = e->st.Size;
                content = true;
            }
        } else {
            continue;  // devices and sockets aren't part of a layer
        }
        if (auto we = tw->WriteHeader(h)) return std::format("can't write {} in a layer: {}", name, we.Error().str());
        if (!content) continue;
        auto [in, oerr] = gos::Open(p);
        if (oerr) return std::format("can't read {}: {}", e->path, oerr.Error().str());
        auto [n, copyErr] = gopp::io::Copy(*tw, *in);
        in->Close();
        if (copyErr || n != e->st.Size) return std::format("can't write {} in a layer: {}", name, copyErr ? copyErr.Error().str() : "it changed size");
    }
    if (auto ce = tw->Close()) return std::format("can't write {}: {}", file, ce.Error().str());
    if (auto ce = f->Close()) return std::format("can't write {}: {}", file, ce.Error().str());
    return std::nullopt;
}

#endif  // _WIN32

}  // namespace jolt::oci
