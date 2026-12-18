// jolt generate maven.lock (JAVA-002): resolves a java toolchain's Maven artifacts
// from a repository's POMs, the highest requested version of each artifact
// winning, and computes the lock of JAVA-001 rule 5 from the jars it
// fetches. It runs no command and no code of the artifacts.
#pragma once

#include "java/maven.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::java {

// A file of the repository by its path in the Maven layout: its content,
// or why it couldn't be fetched; not_found for a 404.
struct Fetched {
    std::optional<std::string> content;
    bool not_found = false;
    std::string error;  // names the URL
};
using RepositoryFetch = std::function<Fetched(const std::string& path)>;

// What a toolchain's definition asks for (JAVA-001 rule 4).
struct LockRequest {
    std::string toolchain;
    std::vector<std::string> artifacts, boms, exclusions;
};

// The lock of the request's artifacts (JAVA-002 rules 3 to 5), or an error
// naming the toolchain, the artifact and the reason (rule 7): for a file
// the repository doesn't hold, the chain of artifacts that requires it.
std::variant<Lock, std::string> Resolve(const LockRequest& request, const RepositoryFetch& fetch);

// The lines jolt generate maven.lock prints for a lock written over old (rule 6):
// one per artifact added, removed or changed, by groupId, artifactId and
// classifier, with its old and new version.
std::vector<std::string> LockChanges(const std::optional<Lock>& old, const Lock& now);

// The fetch of RepositoryFetch from an https repository with download's
// options, through files in tmp.
RepositoryFetch HttpFetch(const std::string& repository, const download::Options& o, const std::string& tmp);

}  // namespace jolt::java
