#include "engine/discover.hpp"

#include <gopp/runtime.hpp>

#include <cerrno>
#include <filesystem>
#include <format>
#include <memory>
#include <system_error>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace jolt::engine {

namespace fs = std::filesystem;

std::variant<std::string, std::string> FindWorkspace(const std::string& start, const std::string& shown_start) {
    std::error_code ec;
    fs::path dir = fs::absolute(start, ec);
    if (ec) dir = start;
    for (;;) {
        if (fs::is_regular_file(dir / "jolt.workspace", ec)) return std::variant<std::string, std::string>(std::in_place_index<0>, dir.string());
        fs::path parent = dir.parent_path();
        if (parent == dir || parent.empty()) break;
        dir = parent;
    }
    return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("no jolt.workspace found in {} or any parent directory", shown_start));
}

namespace {

std::int64_t mtimeNs(const struct stat& st) {
#if defined(__APPLE__)
    return static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
    return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
}

std::string errText(int err) { return std::generic_category().message(err); }

struct Listing {
    std::vector<std::string> recipes;  // its jolt.build, if any
    std::vector<ident::IndexEntry> entries;
    std::vector<std::string> subdirs;
};

// Reads the directory rel of the walk: only system calls, which run as a
// blocking call of the fiber (gopp::runtime::blocking), so that a long
// listing doesn't hold the fiber's processor; the error if it can't be read.
std::optional<std::string> readDirectory(const DiscoverOptions& opts, const std::string& rel, Listing& out) {
    fs::path dir = rel.empty() ? fs::path(opts.root) : fs::path(opts.root) / rel;
    const std::string shown = rel.empty() ? std::string(".") : rel;
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR* d = fd < 0 ? nullptr : ::fdopendir(fd);
    if (!d) {
        int err = errno;
        if (fd >= 0) ::close(fd);
        return std::format("{}: can't read the directory: {}", shown, errText(err));
    }
    struct Closer {
        DIR* d;
        ~Closer() { ::closedir(d); }
    } closer{d};
    const bool index = static_cast<bool>(opts.on_listing);
    std::vector<ident::IndexEntry>& entries = out.entries;
    std::vector<std::string>& subdirs = out.subdirs;
    for (;;) {
        errno = 0;
        struct dirent* de = ::readdir(d);
        if (!de) {
            if (errno) return std::format("{}: can't read the directory: {}", shown, errText(errno));
            break;
        }
        std::string_view name = de->d_name;
        if (name == "." || name == "..") continue;
        // The entry itself, for its type and, for the index, its size, time
        // and mode: symbolic links are never followed.
        struct stat st{};
        unsigned char type = de->d_type;
        if (index || type == DT_UNKNOWN) {
            if (::fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT) continue;  // removed since it was listed
                return std::format("{}: can't read {}: {}", shown, name, errText(errno));
            }
            type = S_ISREG(st.st_mode) ? DT_REG : S_ISDIR(st.st_mode) ? DT_DIR : S_ISLNK(st.st_mode) ? DT_LNK : DT_UNKNOWN;
        }
        std::string child = rel.empty() ? std::string(name) : rel + "/" + std::string(name);
        if (type == DT_DIR) {
            // Hidden directories (and with them the output directory .jolt)
            // and excluded ones aren't walked; symbolic links are never
            // followed, since their type isn't directory.
            if (name.starts_with(".") || opts.exclude.contains(child)) continue;
            // A directory with its own jolt.workspace is another workspace;
            // an included one has a walk of its own (DSL-022).
            struct stat ws;
            if (::fstatat(fd, (std::string(name) + "/jolt.workspace").c_str(), &ws, 0) == 0) continue;
            if (index) entries.push_back(ident::MakeIndexEntry(child, ident::IndexType::directory));
            subdirs.push_back(std::move(child));
        } else if (type == DT_REG) {
            if (name == "jolt.build") out.recipes.push_back(child);
            if (index) {
                ident::IndexEntry e = ident::MakeIndexEntry(child, ident::IndexType::file);
                e.executable = st.st_mode & S_IXUSR;
                e.size = static_cast<std::uint64_t>(st.st_size);
                e.mtime_ns = mtimeNs(st);
                entries.push_back(std::move(e));
            }
        } else if (type == DT_LNK && index) {
            ident::IndexEntry e = ident::MakeIndexEntry(child, ident::IndexType::symlink);
            e.size = static_cast<std::uint64_t>(st.st_size);
            e.mtime_ns = mtimeNs(st);
            std::string target(static_cast<std::size_t>(st.st_size > 0 ? st.st_size : 255) + 1, '\0');
            for (;;) {
                ssize_t n = ::readlinkat(fd, de->d_name, target.data(), target.size());
                if (n < 0) {
                    if (errno == ENOENT) break;
                    return std::format("{}: can't read the symbolic link {}: {}", shown, name, errText(errno));
                }
                if (static_cast<std::size_t>(n) < target.size()) {
                    target.resize(static_cast<std::size_t>(n));
                    e.target = std::move(target);
                    entries.push_back(std::move(e));
                    break;
                }
                target.resize(target.size() * 2);
            }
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
    if (auto e = gopp::runtime::blocking([&] { return readDirectory(opts, rel, l); })) return *e;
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
    });
}

}  // namespace

void AddDiscovery(Build& b, DiscoverOptions opts) {
    std::string start = opts.start;
    addDirectory(b, std::make_shared<const DiscoverOptions>(std::move(opts)), start);
}

}  // namespace jolt::engine
