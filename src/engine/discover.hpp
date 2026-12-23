// Finding the workspace and discovering its recipes (ENGINE-001).
#pragma once

#include "engine/build.hpp"
#include "ident/index.hpp"

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <variant>

namespace jolt::engine {

// The nearest directory, starting at start and walking up through its
// parents, that contains a file named jolt.workspace (index 0); or the
// error "no jolt.workspace found in <start> or any parent directory"
// (index 1).
std::variant<std::string, std::string> FindWorkspace(const std::string& start, const std::string& shown_start);

struct DiscoverOptions {
    std::string root;       // the workspace root on disk
    // The workspace-relative directory the walk starts at: the workspace
    // root, or an included workspace's root (DSL-022).
    std::string start;
    std::set<std::string> exclude;    // workspace-relative directories not walked (DSL-011)
    // Called for each recipe found, with its workspace-relative path, from
    // the job that found it, so that it can add the recipe's parse job.
    std::function<void(JobContext&, const std::string&)> on_recipe;
    // Called with each directory's entries as the walk's lstat gives them,
    // for the workspace index (DIST-001, ADR-0019): its regular files,
    // symbolic links (never followed) and the subdirectories it walks, with
    // workspace-relative paths, and the directory's own entry, none for the
    // workspace root. Without it, entries aren't read beyond their type.
    std::function<void(std::optional<ident::IndexEntry>, std::vector<ident::IndexEntry>)> on_listing;
    // Called with each directory the walk sees and doesn't walk into, by its
    // workspace-relative path: a hidden or an excluded one, or another
    // workspace's root; for the index, which lists directories from what
    // the walk read (ENGINE-020 rule 3).
    std::function<void(const std::string&)> on_unlisted;
    // Called when a directory can't be read, which fails its job
    // (ENGINE-001), and when a directory's job is cancelled before it lists
    // the directory (ENGINE-003 rule 14): the walk is incomplete.
    std::function<void()> on_error;
    // Called before a directory is listed; for tests.
    std::function<void(const std::string&)> before_listing;
    // Called when a directory's job is added, and when it has finished or
    // was cancelled before it ran.
    std::function<void()> job_added;
    std::function<void()> job_done;
};

// Adds the jobs that walk the workspace: one per directory, each adding the
// jobs of its subdirectories and calling on_recipe for a jolt.build as soon
// as it is listed, without waiting for the rest of the walk. The jobs run in
// parallel; the workspace index shares their walk (ADR-0019).
void AddDiscovery(Build& b, DiscoverOptions opts);

}  // namespace jolt::engine
