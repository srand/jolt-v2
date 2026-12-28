#include "cache/links.hpp"
#include "files/paths.hpp"
#include "util/errors.hpp"

#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>

#include <format>
#include <system_error>
#include <map>
#include <set>
#include <variant>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace jolt::cache {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// A go++ error as the std::error_code std::filesystem gave: an errno's code
// (strerror's message).
std::error_code errorCode(const gopp::error& err) {
    if (!err) return {};
    if (const auto* e = errors::As<syscall::Errno>(err)) return std::error_code(e->Code, std::generic_category());
    return std::make_error_code(std::errc::io_error);
}

std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> out;
    std::size_t k = 0;
    for (;;) {
        std::size_t slash = p.find('/', k);
        out.push_back(p.substr(k, slash == std::string::npos ? std::string::npos : slash - k));
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    return out;
}

std::string join(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : "/") + p;
    return out;
}

enum class Broken { absolute, outside, nothing };

// The artifact's entries as the target rule sees them.
class Index {
public:
    explicit Index(const std::vector<FileEntry>& entries) {
        for (const auto& e : entries) {
            // An empty directory is a directory a link may name (CACHE-005).
            if (e.IsLink()) links_.emplace(e.path, e.link_target);
            else if (e.IsDirectory()) dirs_.insert(e.path);
            else files_.insert(e.path);
            for (auto slash = e.path.find('/'); slash != std::string::npos; slash = e.path.find('/', slash + 1)) dirs_.insert(e.path.substr(0, slash));
        }
        empty_ = entries.empty();
    }

    const std::map<std::string, std::string>& Links() const { return links_; }

    // What the link at path with target names: its path in the artifact.
    std::variant<std::string, Broken> Resolve(const std::string& path, const std::string& target, std::size_t depth = 0) const {
        if (target.empty() || target.starts_with("/")) return Broken::absolute;
        // A cycle nests without end; a chain nests at most once per link.
        if (depth > links_.size()) return Broken::nothing;
        std::vector<std::string> cur = split(path);
        cur.pop_back();
        std::vector<std::string> parts = split(target);
        for (std::size_t k = 0; k < parts.size(); ++k) {
            const std::string& p = parts[k];
            if (p.empty() || p == ".") continue;
            if (p == "..") {
                if (cur.empty()) return Broken::outside;
                cur.pop_back();
                continue;
            }
            cur.push_back(p);
            std::string at = join(cur);
            if (auto l = links_.find(at); l != links_.end()) {
                auto r = Resolve(at, l->second, depth + 1);
                // A chain through a link with an absolute target leads
                // outside the artifact.
                if (auto* b = std::get_if<Broken>(&r)) return *b == Broken::absolute ? Broken::outside : *b;
                const std::string& to = std::get<std::string>(r);
                cur = to.empty() ? std::vector<std::string>{} : split(to);
                at = to;
            }
            // Every element before the last is a directory of the artifact,
            // as the OS resolves it; the last is a file or a directory.
            bool last = true;
            for (std::size_t m = k + 1; m < parts.size(); ++m) {
                if (!parts[m].empty() && parts[m] != ".") last = false;
            }
            const bool dir = at.empty() ? !empty_ : dirs_.contains(at);
            if (!dir && !(last && files_.contains(at))) return Broken::nothing;
        }
        std::string at = join(cur);
        if (at.empty() ? empty_ : !dirs_.contains(at) && !files_.contains(at)) return Broken::nothing;
        return at;
    }

    // Where the target of the link at path leads, as Resolve finds it, and
    // the links it passes through on the way, each with where it is: from
    // is the position of the link's directory, counted from the directory
    // of the link the trace started at (CACHE-004 rule 9). Nothing if the
    // link breaks the target rule.
    struct Traced {
        std::string path;
        std::vector<std::string> at;
    };
    std::optional<Traced> Trace(const std::string& path, const std::string& target, std::vector<std::string> from, std::vector<LinkNeed>& through,
                                std::size_t depth = 0) const {
        if (target.empty() || target.starts_with("/")) return std::nullopt;
        if (depth > links_.size()) return std::nullopt;
        std::vector<std::string> cur = split(path);
        cur.pop_back();
        std::vector<std::string> at = std::move(from);
        auto up = [&] {
            if (!at.empty() && at.back() != "..") at.pop_back();
            else at.push_back("..");
        };
        std::vector<std::string> parts = split(target);
        for (std::size_t k = 0; k < parts.size(); ++k) {
            const std::string& p = parts[k];
            if (p.empty() || p == ".") continue;
            if (p == "..") {
                if (cur.empty()) return std::nullopt;
                cur.pop_back();
                up();
                continue;
            }
            cur.push_back(p);
            at.push_back(p);
            std::string here = join(cur);
            if (auto l = links_.find(here); l != links_.end()) {
                through.push_back(LinkNeed{here, join(at)});
                std::vector<std::string> dir = at;
                dir.pop_back();
                auto r = Trace(here, l->second, std::move(dir), through, depth + 1);
                if (!r) return std::nullopt;
                cur = r->path.empty() ? std::vector<std::string>{} : split(r->path);
                at = std::move(r->at);
                here = r->path;
            }
            bool last = true;
            for (std::size_t m = k + 1; m < parts.size(); ++m) {
                if (!parts[m].empty() && parts[m] != ".") last = false;
            }
            const bool dir = here.empty() ? !empty_ : dirs_.contains(here);
            if (!dir && !(last && files_.contains(here))) return std::nullopt;
        }
        std::string here = join(cur);
        if (here.empty() ? empty_ : !dirs_.contains(here) && !files_.contains(here)) return std::nullopt;
        return Traced{here, at};
    }

    bool IsDir(const std::string& path) const { return path.empty() ? !empty_ : dirs_.contains(path); }

private:
    std::set<std::string> files_, dirs_;
    std::map<std::string, std::string> links_;
    bool empty_ = true;
};

}  // namespace

std::string RelativeLinkTarget(const std::string& path, const std::string& target) {
    std::vector<std::string> dir;
    for (const auto& p : split(path)) {
        if (!p.empty() && p != ".") dir.push_back(p);
    }
    if (!dir.empty()) dir.pop_back();
    // The target's path from the root, and how far it first climbs above it.
    std::vector<std::string> to;
    std::size_t above = 0;
    for (const auto& p : split(target)) {
        if (p.empty() || p == ".") continue;
        if (p != "..") to.push_back(p);
        else if (!to.empty()) to.pop_back();
        else ++above;
    }
    std::size_t common = 0;
    while (above == 0 && common < dir.size() && common < to.size() && dir[common] == to[common]) ++common;
    std::vector<std::string> out(dir.size() - common + above, "..");
    out.insert(out.end(), to.begin() + static_cast<std::ptrdiff_t>(common), to.end());
    return out.empty() ? std::string(".") : join(out);
}

std::optional<std::string> CheckLinks(const std::vector<FileEntry>& entries) {
    Index idx(entries);
    for (const auto& [path, target] : idx.Links()) {
        auto r = idx.Resolve(path, target);
        auto* b = std::get_if<Broken>(&r);
        if (!b) continue;
        switch (*b) {
        case Broken::absolute:
            return std::format("the symbolic link \"{}\" has the target \"{}\", which isn't relative: a link's target must be relative and name a file or "
                               "directory of the same artifact",
                               path, target);
        case Broken::outside:
            return std::format("the symbolic link \"{}\" has the target \"{}\", which leads outside the artifact", path, target);
        case Broken::nothing:
            return std::format("the symbolic link \"{}\" has the target \"{}\", which names nothing in the artifact", path, target);
        }
    }
    return std::nullopt;
}

std::optional<std::string> ResolveLink(const std::vector<FileEntry>& entries, const std::string& path) {
    Index idx(entries);
    auto l = idx.Links().find(path);
    if (l == idx.Links().end()) return std::nullopt;
    auto r = idx.Resolve(path, l->second);
    if (auto* s = std::get_if<std::string>(&r)) return *s;
    return std::nullopt;
}

std::vector<LinkNeed> LinkNeeds(const std::vector<FileEntry>& entries, const std::string& path) {
    Index idx(entries);
    auto l = idx.Links().find(path);
    if (l == idx.Links().end()) return {};
    std::vector<LinkNeed> out;
    auto traced = idx.Trace(path, l->second, {}, out);
    if (!traced) return {};
    const std::string at = join(traced->at);
    if (!traced->path.empty()) out.push_back(LinkNeed{traced->path, at});
    if (idx.IsDir(traced->path)) {
        // A directory: everything below it.
        const std::string below = traced->path.empty() ? std::string() : traced->path + "/";
        for (const auto& e : entries) {
            if (e.path.empty() || !e.path.starts_with(below) || e.path == traced->path) continue;
            const std::string rest = e.path.substr(below.size());
            out.push_back(LinkNeed{e.path, at.empty() ? rest : at + "/" + rest});
        }
    }
    return out;
}

bool LinksUnavailable() {
#if defined(_WIN32)
    // Asked once, by creating a link in the temporary directory, under
    // sync::Once: the file calls park.
    static sync::Once once;
    static bool unavailable = false;
    once.Do([] {
        std::string p = filepath::Join(os::TempDir(), std::format("jolt-link-probe-{}", static_cast<unsigned long>(::GetCurrentProcessId()))).str();
        (void)os::Remove(p);
        unavailable = static_cast<bool>(os::Symlink("probe-target", p));
        (void)os::Remove(p);
    });
    return unavailable;
#else
    return false;
#endif
}

void MakeLinkedDirectory([[maybe_unused]] const std::vector<FileEntry>& entries, [[maybe_unused]] const std::string& path,
                         [[maybe_unused]] const std::string& to) {
#if defined(_WIN32)
    if (!to.ends_with("/" + path)) return;
    auto named = ResolveLink(entries, path);
    if (!named || named->empty()) return;
    for (const auto& e : entries) {
        if ((e.IsDirectory() && e.path == *named) || e.path.starts_with(*named + "/")) {
            (void)os::MkdirAll(to.substr(0, to.size() - path.size()) + *named, 0777);
            return;
        }
    }
#endif
}

std::error_code PlaceLink(const std::string& target, const std::string& to) {
    if (auto [fi, err] = os::Lstat(to); !err) {
        if (auto rerr = os::Remove(to)) return errorCode(rerr);
    }
    return errorCode(os::Symlink(target, to));
}

namespace {

// A link's copy nests at most this deep, as the OS follows at most 40 links.
constexpr int MaxCopyDepth = 40;

std::optional<std::string> copyNamed(const std::vector<FileEntry>& entries, const std::string& path, const std::string& to,
                                     const std::function<std::string(const FileEntry&)>& source, int depth) {
    if (depth > MaxCopyDepth) return std::format("the symbolic link \"{}\" leads to copies nested more than {} deep", path, MaxCopyDepth);
    auto named = ResolveLink(entries, path);
    if (!named) return std::format("the symbolic link \"{}\" names nothing in the artifact", path);
    (void)os::MkdirAll(filepath::Dir(to), 0777);
    for (const auto& e : entries) {
        if (e.path != *named || e.IsDirectory()) continue;
        if (auto err = ReplaceByCopy(source(e), to)) return std::format("{}: {}", to, util::ErrnoText(err));
        return std::nullopt;
    }
    // A directory: everything below it, its links copied the same way.
    (void)os::MkdirAll(to, 0777);
    const std::string below = named->empty() ? std::string() : *named + "/";
    for (const auto& e : entries) {
        if (!e.path.starts_with(below)) continue;
        std::string at = to + "/" + e.path.substr(below.size());
        if (e.IsLink()) {
            if (auto err = copyNamed(entries, e.path, at, source, depth + 1)) return err;
            continue;
        }
        if (e.IsDirectory()) {
            if (auto err = os::MkdirAll(at, 0777)) return std::format("{}: {}", at, util::ErrnoText(err));
            continue;
        }
        (void)os::MkdirAll(filepath::Dir(at), 0777);
        if (auto err = ReplaceByCopy(source(e), at)) return std::format("{}: {}", at, util::ErrnoText(err));
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::string> PlaceLinkCopy(const std::vector<FileEntry>& entries, const std::string& path, const std::string& to,
                                         const std::function<std::string(const FileEntry&)>& source) {
    (void)os::RemoveAll(to);
    return copyNamed(entries, path, to, source, 0);
}

ident::Digest ContentDigest(const FileEntry& e) {
    // An empty directory by its path alone (IDENT-001, CACHE-005): the same
    // digest for every one, so that only its path counts.
    if (e.IsDirectory()) return ident::HashBytes("directory\n");
    if (!e.IsLink()) return e.hash;
    return ident::HashBytes("symlink\n" + e.link_target);
}

gopp::error ReplaceByCopy(const std::string& from, const std::string& to) {
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = in->Stat();
    if (serr) return serr;
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0200);
    if (oerr) return oerr;
    if (auto e = out->Chmod(fi->Mode() & (os::ModePerm | os::ModeSetuid | os::ModeSetgid | os::ModeSticky))) return e;
    auto [n, cerr] = io::Copy(*out, *in);
    (void)n;
    auto clerr = out->Close();
    return cerr ? cerr : clerr;
}

}  // namespace jolt::cache
