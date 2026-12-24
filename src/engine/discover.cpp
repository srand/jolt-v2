#include "engine/discover.hpp"
#include "files/paths.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <cstring>
#include <format>
#include <memory>
#include <tuple>
#include <vector>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

std::variant<std::string, std::string> FindWorkspace(const std::string& start, const std::string& shown_start) {
    auto [abs, err] = filepath::Abs(start);
    std::string dir = err ? start : abs.str();
    for (;;) {
        auto [fi, serr] = os::Stat(filepath::Join(dir, "jolt.workspace"));
        if (!serr && fi->Mode().IsRegular()) return std::variant<std::string, std::string>(std::in_place_index<0>, dir);
        std::string parent = filepath::Dir(dir).str();
        if (parent == dir || parent.empty()) break;
        dir = parent;
    }
    return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("no jolt.workspace found in {} or any parent directory", shown_start));
}

namespace {

// The error's text, as strerror writes its errno.
std::string errText(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::strerror(e->Code);
    return err ? std::string(err.Error().view()) : std::string();
}

struct Listing {
    std::vector<std::string> recipes;  // its jolt.build, if any
    std::vector<ident::IndexEntry> entries;
    std::vector<std::string> subdirs;
};

// Reads the directory rel of the walk, in directory order: go++'s file
// calls, which park the fiber rather than hold its processor during a long
// listing; the error if it can't be read.
std::optional<std::string> readDirectory(const DiscoverOptions& opts, const std::string& rel, Listing& out) {
    std::string dir = rel.empty() ? opts.root : filepath::Join(opts.root, rel).str();
    const std::string shown = rel.empty() ? std::string(".") : rel;
    auto [d, oerr] = os::Open(dir);
    if (oerr) return std::format("{}: can't read the directory: {}", shown, errText(oerr));
    // With an index, each entry itself, for its type, size, time and mode:
    // relative to the open directory, which looks up one name and not the
    // whole path again, and symbolic links are never followed. Without
    // one, its type as the directory gives it.
    const bool index = static_cast<bool>(opts.on_listing);
    std::vector<gopp::ptr<os::FileInfo>> infos;
    std::vector<gopp::ptr<os::DirEntry>> list;
    gopp::error rerr;
    if (index) {
        std::tie(infos, rerr) = d->Readdir(-1);  // without the entries removed since it was listed
    } else {
        std::tie(list, rerr) = d->ReadDir(-1);
    }
    d->Close();
    if (rerr) {
        if (const auto* pe = gopp::errors::As<gopp::fs::PathError>(rerr); pe && pe->Op.view() == "fstatat") {
            return std::format("{}: can't read {}: {}", shown, filepath::Base(pe->Path).str(), errText(rerr));
        }
        return std::format("{}: can't read the directory: {}", shown, errText(rerr));
    }
    std::vector<ident::IndexEntry>& entries = out.entries;
    std::vector<std::string>& subdirs = out.subdirs;
    const std::size_t count = index ? infos.size() : list.size();
    for (std::size_t k = 0; k < count; ++k) {
        gopp::ptr<os::FileInfo> fi = index ? infos[k] : nullptr;
        std::string name = index ? fi->Name().str() : list[k]->Name().str();
        std::string path = filepath::Join(dir, name).str();
        const os::FileMode type = index ? fi->Mode().Type() : list[k]->Type();
        std::string child = rel.empty() ? name : rel + "/" + name;
        if (type.IsDir()) {
            // Hidden directories (and with them the output directory .jolt)
            // and excluded ones aren't walked; symbolic links are never
            // followed, since their type isn't directory.
            if (name.starts_with(".") || opts.exclude.contains(child)) {
                if (opts.on_unlisted) opts.on_unlisted(child);
                continue;
            }
            // A directory with its own jolt.workspace is another workspace;
            // an included one has a walk of its own (DSL-022).
            if (auto [ws, werr] = os::Stat(filepath::Join(path, "jolt.workspace")); !werr) {
                if (opts.on_unlisted) opts.on_unlisted(child);
                continue;
            }
            if (index) entries.push_back(ident::MakeIndexEntry(child, ident::IndexType::directory));
            subdirs.push_back(std::move(child));
        } else if (type.IsRegular()) {
            if (name == "jolt.build") out.recipes.push_back(child);
            if (index) {
                ident::IndexEntry e = ident::MakeIndexEntry(child, ident::IndexType::file);
                e.executable = static_cast<bool>(fi->Mode() & 0100);
                e.size = static_cast<std::uint64_t>(fi->Size());
                e.mtime_ns = fi->ModTime().UnixNano();
                entries.push_back(std::move(e));
            }
        } else if ((type & os::ModeSymlink) && index) {
            ident::IndexEntry e = ident::MakeIndexEntry(child, ident::IndexType::symlink);
            e.size = static_cast<std::uint64_t>(fi->Size());
            e.mtime_ns = fi->ModTime().UnixNano();
            auto [target, lerr] = filepath::Readlink(path);
            if (lerr) {
                if (gopp::errors::Is(lerr, gopp::syscall::ENOENT_)) continue;
                return std::format("{}: can't read the symbolic link {}: {}", shown, name, errText(lerr));
            }
            e.target = target.str();
            entries.push_back(std::move(e));
        }
        // Other kinds of files (FIFOs, sockets, devices) aren't workspace
        // files.
    }
    return std::nullopt;
}

// Lists the directory rel of the walk: calls on_recipe for its jolt.build,
// gives the index its entries, and returns the subdirectories to walk.
std::variant<std::vector<std::string>, std::string> listDirectory(JobContext& ctx, const DiscoverOptions& opts, const std::string& rel) {
    Listing l;
    if (auto e = readDirectory(opts, rel, l)) return *e;
    for (const auto& r : l.recipes) opts.on_recipe(ctx, r);
    if (opts.on_listing) {
        std::optional<ident::IndexEntry> self;
        if (!rel.empty()) self = ident::MakeIndexEntry(rel, ident::IndexType::directory);
        opts.on_listing(std::move(self), std::move(l.entries));
    }
    return std::move(l.subdirs);
}

void addDirectory(Build& b, std::shared_ptr<const DiscoverOptions> opts, const std::string& rel) {
    if (opts->job_added) opts->job_added();
    b.Add(JobSpec{
        "discover",
        rel.empty() ? std::string(".") : rel,
        {},
        [opts, rel](JobContext& ctx) -> JobError {
            struct Done {
                const DiscoverOptions& o;
                ~Done() {
                    if (o.job_done) o.job_done();
                }
            } done{*opts};
            if (opts->before_listing) opts->before_listing(rel);
            auto listed = listDirectory(ctx, *opts, rel);
            if (auto* e = std::get_if<std::string>(&listed)) {
                if (opts->on_error) opts->on_error();
                return *e;
            }
            for (const auto& child : std::get<std::vector<std::string>>(listed)) addDirectory(ctx.build(), opts, child);
            return std::nullopt;
        },
        /*runs_after_stop=*/true,
        [opts] {
            if (opts->on_error) opts->on_error();
            if (opts->job_done) opts->job_done();
        },
    });
}

}  // namespace

void AddDiscovery(Build& b, DiscoverOptions opts) {
    std::string start = opts.start;
    addDirectory(b, std::make_shared<const DiscoverOptions>(std::move(opts)), start);
}

}  // namespace jolt::engine
