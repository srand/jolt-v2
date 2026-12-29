// The fixed paths below /jolt that a job's command, environment and files
// name (its source directory /jolt/src, Jolt's helper programs), where the
// sandbox can't show a file at another path than its own: on Windows and
// macOS a job sees everything at its real path (SANDBOX-001 rule 18). Jolt
// puts the real paths in their place there. Portable, so that it is tested
// on every OS.
#pragma once

#include <string>
#include <vector>

namespace jolt::engine {

struct PlacedPath {
    std::string at;    // the fixed path, as /jolt/src
    std::string path;  // where that is on this machine
};

// s with each fixed path of placed in it, alone or with a path below it,
// replaced with where it is; the longest one that matches counts. Only
// where a path starts: at the beginning of s, after white space, a quote or
// one of "=,;(@", or after a one-letter option (-I/jolt/src). A real path
// that happens to hold the same directories (C:/git/jolt/src) stays.
std::string AtRealPaths(const std::string& s, const std::vector<PlacedPath>& placed);

}  // namespace jolt::engine
