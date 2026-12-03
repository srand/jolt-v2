#include "cache/links.hpp"

#include <filesystem>
#include <format>
#include <map>
#include <set>
#include <variant>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace jolt::cache {

namespace fs = std::filesystem;

namespace {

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

bool LinksUnavailable() {
#if defined(_WIN32)
    // Asked once, by creating a link in the temporary directory.
    static const bool unavailable = [] {
        std::error_code ec;
        fs::path p = fs::temp_directory_path(ec) / std::format("jolt-link-probe-{}", static_cast<unsigned long>(::GetCurrentProcessId()));
        fs::remove(p, ec);
        fs::create_symlink("probe-target", p, ec);
        bool failed = static_cast<bool>(ec);
        fs::remove(p, ec);
        return failed;
    }();
    return unavailable;
#else
    return false;
#endif
}

std::error_code PlaceLink(const std::string& target, const std::string& to) {
    std::error_code ec;
    fs::file_status st = fs::symlink_status(to, ec);
    ec.clear();
    if (fs::exists(st) || fs::is_symlink(st)) {
        fs::remove(to, ec);
        if (ec) return ec;
    }
    fs::create_symlink(target, to, ec);
    return ec;
}

namespace {

// A link's copy nests at most this deep, as the OS follows at most 40 links.
constexpr int MaxCopyDepth = 40;

std::optional<std::string> copyNamed(const std::vector<FileEntry>& entries, const std::string& path, const fs::path& to,
                                     const std::function<fs::path(const FileEntry&)>& source, int depth) {
    if (depth > MaxCopyDepth) return std::format("the symbolic link \"{}\" leads to copies nested more than {} deep", path, MaxCopyDepth);
    auto named = ResolveLink(entries, path);
    if (!named) return std::format("the symbolic link \"{}\" names nothing in the artifact", path);
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    for (const auto& e : entries) {
        if (e.path != *named || e.IsDirectory()) continue;
        fs::copy_file(source(e), to, fs::copy_options::overwrite_existing, ec);
        if (ec) return std::format("{}: {}", to.string(), ec.message());
        return std::nullopt;
    }
    // A directory: everything below it, its links copied the same way.
    fs::create_directories(to, ec);
    const std::string below = named->empty() ? std::string() : *named + "/";
    for (const auto& e : entries) {
        if (!e.path.starts_with(below)) continue;
        fs::path at = to / e.path.substr(below.size());
        if (e.IsLink()) {
            if (auto err = copyNamed(entries, e.path, at, source, depth + 1)) return err;
            continue;
        }
        if (e.IsDirectory()) {
            fs::create_directories(at, ec);
            if (ec) return std::format("{}: {}", at.string(), ec.message());
            continue;
        }
        fs::create_directories(at.parent_path(), ec);
        fs::copy_file(source(e), at, fs::copy_options::overwrite_existing, ec);
        if (ec) return std::format("{}: {}", at.string(), ec.message());
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::string> PlaceLinkCopy(const std::vector<FileEntry>& entries, const std::string& path, const std::string& to,
                                         const std::function<std::string(const FileEntry&)>& source) {
    std::error_code ec;
    fs::remove_all(to, ec);
    return copyNamed(entries, path, to, source, 0);
}

ident::Digest ContentDigest(const FileEntry& e) {
    // An empty directory by its path alone (IDENT-001, CACHE-005): the same
    // digest for every one, so that only its path counts.
    if (e.IsDirectory()) return ident::HashBytes("directory\n");
    if (!e.IsLink()) return e.hash;
    return ident::HashBytes("symlink\n" + e.link_target);
}

}  // namespace jolt::cache
