// jolt build's build modes (DIST-007): where the build's jobs run and which
// caches it uses.
#pragma once

#include <optional>
#include <string_view>

namespace jolt::engine {

enum class BuildMode {
    local,        // -l, --local: the client runs the jobs, with the shared cache (the default)
    local_only,   // -ll, --local-only: the client runs the jobs, with the local cache only
    remote,       // -r, --remote: the jobs go to the cluster (DIST-001)
    remote_only,  // -rr, --remote-only: remote, the client taking no cluster jobs (DIST-001 rule 34)
};

// local, local-only, remote or remote-only.
constexpr std::string_view BuildModeName(BuildMode m) {
    switch (m) {
    case BuildMode::local: return "local";
    case BuildMode::local_only: return "local-only";
    case BuildMode::remote: return "remote";
    case BuildMode::remote_only: return "remote-only";
    }
    return "local";
}

// The mode of a name, as client.conf's mode = "..." writes it; none for
// another value.
constexpr std::optional<BuildMode> ParseBuildMode(std::string_view s) {
    for (BuildMode m : {BuildMode::local, BuildMode::local_only, BuildMode::remote, BuildMode::remote_only}) {
        if (BuildModeName(m) == s) return m;
    }
    return std::nullopt;
}

constexpr bool IsRemote(BuildMode m) { return m == BuildMode::remote || m == BuildMode::remote_only; }

}  // namespace jolt::engine
