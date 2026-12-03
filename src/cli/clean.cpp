#include "cli/clean.hpp"

#include "cache/local.hpp"
#include "engine/discover.hpp"
#include "engine/session.hpp"

#include <gopp/fmt.hpp>

#include <filesystem>
#include <format>

namespace jolt::cli {

using namespace gopp;
namespace fs = std::filesystem;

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

int Clean(const CleanOptions& co, const fs::path& cwd, io::Writer& out, io::Writer& err) {
    fs::path dir = co.cache_dir.empty() ? cache::DefaultDirectory() : co.cache_dir;
    auto opened = cache::LocalCache::Open(dir);
    if (auto* e = std::get_if<std::string>(&opened)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    auto& cache = *std::get<std::unique_ptr<cache::LocalCache>>(opened);
    std::uint64_t freed = 0;
    std::vector<std::string> kept;

    if (co.requests.empty()) {
        // Everything: the workspace's .jolt/out and .jolt/log, and the whole
        // local cache, which other workspaces share, so after asking.
        auto ws = engine::FindWorkspace(cwd, cwd.string());
        if (auto* e = std::get_if<std::string>(&ws)) {
            fmt::Println(err, "{}", *e);
            return 2;
        }
        fmt::Println(out, "The local cache in {} holds {}; every workspace of yours shares it.", dir.string(), human(cache.Size()));
        if (!co.yes) {
            if (!co.terminal || !co.confirm) {
                fmt::Println(err, "jolt clean removes the whole local cache: pass --yes to confirm");
                return 2;
            }
            if (!co.confirm()) return 0;
        }
        std::error_code ec;
        for (const char* d : {".jolt/out", ".jolt/log"}) fs::remove_all(std::get<fs::path>(ws) / d, ec);
        auto [n, held] = cache.RemoveAll();
        freed = n;
        kept = held;
    } else {
        // The artifacts of the requested task instances' jobs, their
        // compiles' include records, and their directories in .jolt/out.
        for (const auto& request : co.requests) {
            engine::SessionOptions opts;
            opts.cwd = cwd;
            opts.cache_dir = dir;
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
            std::error_code ec;
            fs::remove_all(r.inspection->out_dir, ec);
        }
    }
    for (const auto& fp : kept) fmt::Println(out, "kept {}, which a running build holds", fp);
    fmt::Println(out, "freed {}", human(freed));
    return 0;
}

}  // namespace jolt::cli
