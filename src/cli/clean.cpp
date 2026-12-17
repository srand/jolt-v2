#include "cli/clean.hpp"
#include "files/paths.hpp"

#include "cache/local.hpp"
#include "engine/discover.hpp"
#include "engine/session.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <format>

namespace jolt::cli {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string human(std::uint64_t bytes) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024 && u < 4) {
        v /= 1024;
        ++u;
    }
    return u == 0 ? std::format("{} B", bytes) : std::format("{:.1f} {}", v, units[u]);
}

}  // namespace

int Clean(const CleanOptions& co, const std::string& cwd, io::Writer& out, io::Writer& err) {
    std::string dir = co.cache_dir.empty() ? cache::DefaultDirectory() : co.cache_dir;
    auto opened = cache::LocalCache::Open(dir);
    if (auto* e = std::get_if<std::string>(&opened)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    auto& cache = *std::get<std::unique_ptr<cache::LocalCache>>(opened);
    // The staging directories that no process held, which opening the
    // cache removed (ENGINE-012, CACHE-001).
    std::uint64_t freed = cache.Reclaimed();
    std::vector<std::string> kept;
    std::vector<std::string> inUse;  // the roots of images that running jobs use (SANDBOX-008)

    if (co.requests.empty()) {
        // Everything: the workspace's .jolt/out, .jolt/log and .jolt/compdb
        // (IDE-002), and the whole local cache, which other workspaces
        // share, so after asking.
        auto ws = engine::FindWorkspace(cwd, cwd);
        if (auto* e = std::get_if<1>(&ws)) {
            fmt::Println(err, "{}", *e);
            return 2;
        }
        fmt::Println(out, "The local cache in {} holds {}; every workspace of yours shares it.", dir, human(cache.Size()));
        if (!co.yes) {
            if (!co.terminal || !co.confirm) {
                fmt::Println(err, "jolt clean removes the whole local cache: pass --yes to confirm");
                return 2;
            }
            if (!co.confirm()) return 0;
        }
        for (const char* d : {".jolt/out", ".jolt/log", ".jolt/compdb", ".jolt/compdb.links"}) os::RemoveAll(filepath::Join(std::get<0>(ws), d));
        auto removed = cache.RemoveAll();
        freed += removed.freed;
        kept = removed.held;
        inUse = removed.in_use;
    } else {
        // The artifacts of the requested task instances' jobs, their
        // compiles' include records, and their directories in .jolt/out.
        for (const auto& request : co.requests) {
            engine::SessionOptions opts;
            opts.cwd = cwd;
            opts.cache_dir = dir;
            opts.defaults = co.defaults;  // DSL-004
            engine::InspectResult r = engine::InspectTask(opts, request, engine::InspectLevel::debug);
            for (const auto& e : r.errors) fmt::Println(err, "{}", e);
            if (r.exit_code != 0) return r.exit_code;
            if (!r.inspection || !r.inspection->has_instance) {
                fmt::Println(err, "\"{}\": set its parameters without a default to clean it", request);
                return 2;
            }
            for (const auto& j : r.inspection->jobs) {
                if (j.base) cache.RemoveIncludeRecords(*j.base);
                if (!j.fingerprint) continue;
                if (auto n = cache.Remove(*j.fingerprint)) freed += *n;
                else kept.push_back(*j.fingerprint);
            }
            os::RemoveAll(r.inspection->out_dir);
        }
    }
    for (const auto& fp : kept) fmt::Println(out, "kept {}, which a running build holds", fp);
    for (const auto& root : inUse) fmt::Println(out, "kept the image root {}, which a running job uses", root);
    fmt::Println(out, "freed {}", human(freed));
    return 0;
}

}  // namespace jolt::cli
