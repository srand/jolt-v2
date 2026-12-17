#include "ident/tree.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <set>
#include <system_error>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// As CanonicalPath, for the part of p that exists, with the rest joined to
// it (std::filesystem::weakly_canonical).
std::string weaklyCanonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return p;
    std::string head = abs.str(), tail;
    for (;;) {
        if (auto [real, rerr] = filepath::EvalSymlinks(head); !rerr) return tail.empty() ? real.str() : filepath::Join(real, tail).str();
        std::string parent = filepath::Dir(head).str();
        if (parent == head) return abs.str();
        tail = tail.empty() ? filepath::Base(head).str() : filepath::Join(filepath::Base(head), tail).str();
        head = std::move(parent);
    }
}

// Whether the relative path rel climbs out of where it is relative to.
bool climbs(std::string_view rel) { return rel == ".." || rel.starts_with("../"); }

// Paths in std::filesystem::path's order: element by element.
struct PathLess {
    bool operator()(std::string_view a, std::string_view b) const {
        for (;;) {
            if (a.empty() || b.empty()) return a.empty() && !b.empty();
            const std::size_t i = a.find('/'), j = b.find('/');
            const std::string_view x = a.substr(0, i), y = b.substr(0, j);
            if (x != y) return x < y;
            a = i == std::string_view::npos ? std::string_view() : a.substr(i + 1);
            b = j == std::string_view::npos ? std::string_view() : b.substr(j + 1);
            if (a.empty() != b.empty()) return a.empty();
        }
    }
};

}  // namespace

std::pair<std::string, gopp::error> CanonicalPath(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return {{}, err};
    auto [real, rerr] = filepath::EvalSymlinks(abs);
    return {real.str(), rerr};
}

std::string ErrorMessage(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(e->Code);
    return std::string(err->Error().view());
}

std::variant<Digest, std::string> TreeIdentity(const std::string& root, WorkspaceIndex& index, std::vector<std::string>* dirs, const std::string& what,
                                               const std::string& root_name, const std::function<void(Encoder&)>& head,
                                               const std::function<bool(const std::string&)>& skip_dir) {
    struct File {
        std::string rel;
        Digest hash{};
        bool exec = false;
        std::optional<std::string> link;
    };
    std::vector<File> files;
    const std::string real = weaklyCanonical(root);
    auto inside = [&](const std::string& p) {
        auto [rel, err] = filepath::Rel(real, p);
        return !err && !climbs(rel);
    };
    std::set<std::string, PathLess> outside;
    // Every file below root, through links to directories too, as a
    // recursive_directory_iterator with follow_directory_symlink walked it;
    // the first error ends the walk.
    std::optional<std::string> failed;
    std::optional<std::string> readError;
    // Directories still to read, (path, path relative to root): a stack,
    // not recursion, as a link cycle nests until the path is too long.
    std::vector<std::pair<std::string, std::string>> pending;
    auto walk = [&](const std::string& dir, const std::string& prefix) {
        auto [entries, err] = os::ReadDir(dir);
        for (const auto& entry : entries) {
            if (failed || readError) return;
            const std::string name = entry->Name().str();
            const std::string path = dir + "/" + name;
            const std::string rel = prefix.empty() ? name : prefix + "/" + name;
            auto [st, serr] = entry->Info();
            if (serr) {
                readError = ErrorMessage(serr);
                return;
            }
            os::FileMode mode = st->Mode();
            const bool link = (mode & os::ModeSymlink) != 0;
            if (link) {
                File l;
                l.rel = rel;
                auto [target, lerr] = filepath::Readlink(path);
                if (lerr) {
                    failed = std::format("{}'s file {} can't be read: {}", what, path, ErrorMessage(lerr));
                    return;
                }
                l.link = target.str();
                files.push_back(std::move(l));
                auto [resolved, cerr] = CanonicalPath(path);
                if (cerr) continue;  // a dangling link: its target string counts
                if (!inside(resolved)) outside.insert(resolved);
                auto [tst, terr] = os::Stat(resolved);
                if (terr) continue;
                mode = tst->Mode();
            }
            if (mode.IsDir()) {
                if (skip_dir && skip_dir(name)) {
                    if (link) files.pop_back();
                    continue;
                }
                pending.emplace_back(path, rel);
                continue;
            }
            if (!mode.IsRegular()) continue;
            File f;
            f.rel = rel + (link ? "\x01" : "");  // the content behind a link, after the link itself
            auto h = index.Hash(path);
            if (!h) {
                failed = std::format("{}'s file {} can't be read", what, path);
                return;
            }
            f.hash = *h;
            f.exec = (mode & 0100) != 0;
            files.push_back(std::move(f));
        }
        if (err && !failed && !readError) readError = ErrorMessage(err);
    };
    pending.emplace_back(root.ends_with("/") && root.size() > 1 ? root.substr(0, root.size() - 1) : root, "");
    while (!pending.empty() && !failed && !readError) {
        auto [dir, prefix] = std::move(pending.back());
        pending.pop_back();
        walk(dir, prefix);
    }
    if (failed) return *failed;
    if (dirs) {
        dirs->clear();
        dirs->push_back(root);
        for (const auto& d : outside) {
            bool covered = std::any_of(outside.begin(), outside.end(), [&](const std::string& o) {
                auto [r, err] = filepath::Rel(o, d);
                return o != d && !err && !climbs(r);
            });
            if (!covered) dirs->push_back(d);
        }
    }
    if (readError) return std::format("{}'s {} {} can't be read: {}", what, root_name, root, *readError);
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.rel < b.rel; });
    Hasher h;
    Encoder e(h);
    head(e);
    e.List(files.size());
    for (const auto& f : files) {
        e.String(f.rel);
        e.Bool(f.link.has_value());
        if (f.link) {
            e.String(*f.link);
        } else {
            e.Bytes(f.hash);
            e.Bool(f.exec);
        }
    }
    return h.Final();
}

}  // namespace jolt::ident
