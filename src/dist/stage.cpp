#include "dist/stage.hpp"
#include "files/paths.hpp"

#include "cache/links.hpp"

#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace jolt::dist {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// The C library's text of the error's errno, as strerror(3) words it; the
// error's own text if it has none.
std::string errnoText(const gopp::error& e) {
    if (auto* en = errors::As<syscall::Errno>(e)) return std::strerror(en->Code);
    return e.Error().str();
}

// Copies the file from to the new file to, with from's permission bits;
// with overwrite, to may exist and is replaced, otherwise it may not exist.
gopp::error copyFile(const std::string& from, const std::string& to, bool overwrite) {
    auto [in, oerr] = os::Open(from);
    if (oerr) return oerr;
    auto [fi, serr] = in->Stat();
    if (serr) return serr;
    auto [out, cerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | (overwrite ? os::O_TRUNC_ : os::O_EXCL_), 0200);
    if (cerr) return cerr;
    auto [n, werr] = io::Copy(*out, *in);
    if (!werr) werr = out->Chmod(fi->Mode() & (fs::ModePerm | fs::ModeSetuid | fs::ModeSetgid | fs::ModeSticky));
    auto closeErr = out->Close();
    return werr ? werr : closeErr;
}

// Whether path is a regular file, following a symbolic link.
bool isRegularFile(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->Mode().IsRegular();
}

}  // namespace

FetchResult Stager::Fetch(const Digest& root, ObjectStore& remote, std::size_t batch) {
    std::lock_guard lock(mu_);
    FetchResult res;
    if (batch == 0) batch = 1;
    std::map<Digest, std::string> trees;  // fetched tree objects, kept until their subtrees are
    std::map<Digest, Tree> decoded;
    std::set<Digest> seen{root};
    std::vector<ObjectRef> level{{root, true, 0}};
    while (!level.empty()) {
        std::vector<Digest> digests;
        for (const auto& r : level) digests.push_back(r.digest);
        auto held = local_.Has(digests);
        std::vector<ObjectRef> missing;
        for (std::size_t k = 0; k < level.size(); ++k) {
            if (k >= held.size() || !held[k]) missing.push_back(level[k]);
        }
        std::vector<ObjectRef> next;
        for (std::size_t at = 0; at < missing.size(); at += batch) {
            std::vector<ObjectRef> part(missing.begin() + static_cast<std::ptrdiff_t>(at),
                                        missing.begin() + static_cast<std::ptrdiff_t>(std::min(missing.size(), at + batch)));
            auto got = remote.GetKnown(part);
            ++res.gets;
            std::vector<std::pair<Digest, std::string>> files;
            for (std::size_t k = at; k < std::min(missing.size(), at + batch); ++k) {
                const Digest& d = missing[k].digest;
                const bool isTree = missing[k].tree;
                auto it = got.find(d);
                if (it == got.end()) {
                    res.error = std::format("the object {} isn't in the store", ident::Hex(d));
                    return res;
                }
                if (ObjectDigest(it->second) != d) {
                    res.error = std::format("the object {} from the store doesn't have that digest", ident::Hex(d));
                    return res;
                }
                ++res.fetched;
                res.fetched_bytes += it->second.size();
                if (!isTree) {
                    files.emplace_back(d, std::move(it->second));
                    continue;
                }
                auto t = Tree::Decode(it->second);
                if (!t) {
                    res.error = std::format("the object {} isn't a tree", ident::Hex(d));
                    return res;
                }
                for (const auto& e : t->entries) {
                    if (e.kind == EntryKind::symlink) continue;  // its target is in the entry
                    if (seen.insert(e.digest).second) {
                        const bool dir = e.kind == EntryKind::directory;
                        next.push_back(ObjectRef{e.digest, dir, dir ? 0 : e.size});
                    }
                }
                trees.emplace(d, std::move(it->second));
                decoded.emplace(d, std::move(*t));
            }
            if (auto e = local_.Put(files)) {
                res.error = *e;
                return res;
            }
        }
        level = std::move(next);
    }
    // Tree objects after their subtrees, so that the local copies hold a
    // tree only with everything below it.
    std::map<Digest, int> height;
    std::function<int(const Digest&)> heightOf = [&](const Digest& d) -> int {
        if (auto it = height.find(d); it != height.end()) return it->second;
        int h = 0;
        for (const auto& e : decoded.at(d).entries) {
            if (e.kind == EntryKind::directory && decoded.contains(e.digest)) h = std::max(h, heightOf(e.digest) + 1);
        }
        return height[d] = h;
    };
    std::vector<std::pair<int, Digest>> order;
    for (const auto& [d, _] : trees) order.emplace_back(heightOf(d), d);
    std::sort(order.begin(), order.end());
    for (const auto& [h, d] : order) {
        if (auto e = local_.Put({{d, trees.at(d)}})) {
            res.error = *e;
            return res;
        }
    }
    return res;
}

std::optional<std::string> Stager::Place(const Digest& root, const std::string& dest) {
    // Where links can't be made (Windows without permission), each link is
    // placed as a copy of what it names once the files are (CACHE-004).
    const bool copies = cache::LinksUnavailable();
    std::vector<cache::FileEntry> entries;  // with copies: every file, link and empty directory, by its path below dest
    std::function<std::optional<std::string>(const Digest&, const std::string&, const std::string&)> place =
        [&](const Digest& d, const std::string& at, const std::string& rel) -> std::optional<std::string> {
        auto got = local_.Get({d});
        auto t = got.contains(d) ? Tree::Decode(got.at(d)) : std::nullopt;
        if (!t) return std::format("the tree {} isn't held here", ident::Hex(d));
        if (auto err = os::MkdirAll(at, 0777)) return std::format("{}: can't create the directory: {}", at, errnoText(err));
        // An empty directory: an empty tree object (CACHE-005), which a
        // link's copy may name.
        if (copies && t->entries.empty() && !rel.empty()) {
            cache::FileEntry f;
            f.path = rel;
            f.directory = true;
            entries.push_back(std::move(f));
        }
        for (const auto& e : t->entries) {
            std::string p = filepath::Join(at, e.name).str();
            const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
            if (copies && e.kind != EntryKind::directory) {
                cache::FileEntry f;
                f.path = path;
                f.hash = e.digest;
                f.link_target = e.kind == EntryKind::symlink ? e.target : std::string();
                entries.push_back(std::move(f));
            }
            switch (e.kind) {
            case EntryKind::directory:
                if (auto err = place(e.digest, p, path)) return err;
                break;
            case EntryKind::symlink:
                if (copies) break;  // below
                if (auto err = os::Symlink(e.target, p)) return std::format("{}: can't create the link: {}", p, errnoText(err));
                break;
            case EntryKind::file:
            case EntryKind::executable: {
                std::string from = local_.PathOf(e.digest);
                if (e.kind == EntryKind::executable) {
                    // An executable copy beside the object, as links share
                    // their permissions.
                    std::string x = from + ".x";
                    if (!isRegularFile(x)) {
                        std::string tmp = x + ".tmp";
                        copyFile(from, tmp, true);
                        os::Chmod(tmp, 0555);
                        os::Rename(tmp, x);
                    }
                    from = x;
                }
                if (os::Link(from, p)) {
                    // Another file system: a read-only copy.
                    if (auto err = copyFile(from, p, false)) return std::format("{}: can't place the file: {}", p, errnoText(err));
                    if (auto [fi, serr] = os::Stat(p); !serr) os::Chmod(p, fi->Mode() & ~fs::FileMode(0222));
                }
                break;
            }
            }
        }
        return std::nullopt;
    };
    if (auto err = place(root, dest, "")) return err;
    for (const auto& f : entries) {
        if (!f.IsLink()) continue;
        if (auto err = cache::PlaceLinkCopy(entries, f.path, filepath::Join(dest, f.path).str(), [&](const cache::FileEntry& e) { return local_.PathOf(e.hash); })) {
            return std::format("{}: can't place a copy for the link: {}", filepath::Join(dest, f.path).str(), *err);
        }
    }
    return std::nullopt;
}

}  // namespace jolt::dist
