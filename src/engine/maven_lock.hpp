// jolt generate maven.lock [<toolchain>...] (JAVA-002): resolves the named java
// toolchains of the workspace root's rules, or every one that sets
// artifacts, and writes the lock file of each (java/resolve.hpp).
#pragma once

#include "download/download.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace jolt::engine {

struct MavenLockOptions {
    std::string cwd;                           // somewhere in the workspace
    std::vector<std::string> toolchains;       // none: every java toolchain with artifacts
    std::optional<std::string> client_config;  // client.conf, whose maven block names the repository (JAVA-001 rule 8)
    std::string tmp;                           // where fetched files are kept while it runs; the OS's temp directory if empty
    download::Options http;                    // how it sends its requests
    std::function<void(const std::string&)> print;  // what it prints
};

struct MavenLockResult {
    // 0 every named toolchain was locked; 1 one failed (JAVA-002 rule 7);
    // 2 an error in jolt.workspace, the rules files or client.conf.
    int exit_code = 0;
    std::vector<std::string> errors;
};

MavenLockResult MavenLock(const MavenLockOptions& opts);

}  // namespace jolt::engine
