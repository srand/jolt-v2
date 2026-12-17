// The identities of the toolchains a worker identifies when it starts
// (DIST-002), kept in its cache directory before the test starts it, as a
// worker that ran before keeps them (IDENT-003). The worker's start then
// looks them up instead of hashing each toolchain's files, which, read from
// a cold page cache on a machine busy with other tests, takes longer than a
// test waits for the worker to register.
#pragma once

#include "cli/worker.hpp"
#include "files/paths.hpp"
#include "dist/worker_config.hpp"
#include "dist/worker_toolchains.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <string>
#include <variant>

namespace jolt::testing {

// As cli::Worker finds them for o: its file's toolchain list or those
// detected on its PATH, in its cache directory. Nothing if the file can't be
// loaded or names no cache directory; an error identifying a toolchain is
// left for the worker to report.
inline void KeepWorkerToolchainIdentities(const cli::WorkerCliOptions& o) {
    if (!o.config) return;
    auto loaded = dist::LoadWorkerConfig(*o.config);
    if (!std::holds_alternative<dist::WorkerFileConfig>(loaded)) return;
    const auto& c = std::get<dist::WorkerFileConfig>(loaded);
    std::optional<std::string> dir = c.cache_dir;
    if (o.cache_dir) dir = jolt::paths::Abs(*o.cache_dir).first.str();
    if (!dir) return;
    std::string path = o.path ? *o.path : gopp::os::Getenv("PATH").str();
    for (const auto& t : c.toolchains ? *c.toolchains : dist::DetectToolchains(path)) (void)dist::IdentifyToolchain(t, *dir, path);
}

}  // namespace jolt::testing
