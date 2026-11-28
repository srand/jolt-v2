#include "engine/discover.hpp"

#include <format>
#include <memory>
#include <system_error>
#include <vector>

namespace jolt::engine {

namespace fs = std::filesystem;

std::variant<fs::path, std::string> FindWorkspace(const fs::path& start, const std::string& shown_start) {
    std::error_code ec;
    fs::path dir = fs::absolute(start, ec);
    if (ec) dir = start;
    for (;;) {
        if (fs::is_regular_file(dir / "jolt.workspace", ec)) return dir;
        fs::path parent = dir.parent_path();
        if (parent == dir || parent.empty()) break;
        dir = parent;
    }
    return std::format("no jolt.workspace found in {} or any parent directory", shown_start);
}

namespace {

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
            fs::path dir = rel.empty() ? opts->root : opts->root / rel;
            if (opts->before_listing) opts->before_listing(rel);
            std::error_code ec;
            fs::directory_iterator it(dir, ec);
            if (ec) return std::format("{}: can't read the directory: {}", rel.empty() ? "." : rel, ec.message());
            std::vector<std::string> subdirs;
            for (fs::directory_iterator end; it != end; it.increment(ec)) {
                if (ec) return std::format("{}: can't read the directory: {}", rel.empty() ? "." : rel, ec.message());
                std::string name = it->path().filename().string();
                fs::file_status st = it->symlink_status(ec);
                if (ec) return std::format("{}: can't read {}: {}", rel.empty() ? "." : rel, name, ec.message());
                std::string child = rel.empty() ? name : rel + "/" + name;
                if (st.type() == fs::file_type::regular && name == "jolt.build") {
                    opts->on_recipe(ctx, child);
                } else if (st.type() == fs::file_type::directory) {
                    // Hidden directories (and with them the output directory
                    // .jolt) and excluded ones aren't walked; symbolic links
                    // are never followed, since their type isn't directory.
                    if (name.starts_with(".") || opts->exclude.contains(child)) continue;
                    subdirs.push_back(child);
                }
            }
            for (const auto& child : subdirs) {
                // A directory with its own jolt.workspace is another
                // workspace; an included one has a walk of its own (DSL-022).
                if (fs::exists(opts->root / child / "jolt.workspace", ec)) continue;
                addDirectory(ctx.build(), opts, child);
            }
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
