// jolt monitor (ENGINE-017): builds the requests as jolt build does, then
// watches the workspace inputs the build read and builds them again each
// time one changes, until it is interrupted.
#pragma once

#include "cli/build.hpp"

#include <gopp/io.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::cli {

// The inputs jolt monitor watches (ENGINE-017 rule 2), relative to the
// workspace root, /-separated: the files a build read and the directories
// it listed. The root itself is the directory ".".
struct WatchSet {
    std::set<std::string> files;
    std::set<std::string> dirs;
    // The directories the workspaces' exclude lists exclude: nothing in
    // them is watched (ENGINE-017 rule 2).
    std::set<std::string> excluded;

    // N of "watching N files": the files and directories.
    std::size_t Count() const { return files.size() + dirs.size(); }
};

// The inputs of a build among the paths it read and listed (absolute,
// /-separated): those of the workspace at root, without those under a
// directory .jolt or in a directory of excluded, the directories the
// workspaces' exclude lists exclude.
WatchSet WorkspaceInputs(const std::string& root, const std::set<std::string>& files, const std::set<std::string>& dirs,
                         const std::set<std::string>& excluded = {});

// Whether the workspace path rel is one of the directories of excluded, or
// in one.
bool IsExcluded(const std::set<std::string>& excluded, const std::string& rel);

// The workspace path of the absolute /-separated path p, "." for the root
// itself; nothing if it isn't in the workspace at root, or is under a
// directory .jolt.
std::optional<std::string> WorkspacePath(const std::string& root, std::string_view p);

// What happened to a path, as the operating system notifies it.
struct PathEvent {
    bool created = false;   // created, or renamed to this name
    bool removed = false;   // deleted, or renamed from this name
    bool written = false;   // its content written
    bool attrib = false;    // its attributes changed (chmod, touch, link count)
};

// Whether an event of the workspace path rel is a change of the inputs
// (ENGINE-017 rule 3): anything that happens to a watched file, apart from
// a change of attributes alone when same says its size and modification
// time are as they were; a file or directory created, deleted or renamed in
// a watched directory; never anything in an excluded directory. same is
// asked only for such an attribute change.
bool IsChange(const WatchSet& w, const std::string& rel, const PathEvent& e, const std::function<bool()>& same);

// The line that names the changed files before a build starts (ENGINE-017
// rule 4): "changed: a, b and c", sorted, at most 5 names, then
// "and N more".
std::string ChangedLine(const std::set<std::string>& names);

// The line after each build (ENGINE-017 rule 6).
std::string WatchingLine(std::size_t n);

// Runs jolt monitor from directory cwd. Returns its exit code: 130 when
// interrupted, 1 when the operating system refuses to watch an input, 2
// for an error before its first build starts (ENGINE-017 rule 9), and for
// a first build that ends with exit code 2 for anything but an error in
// the recipes (rule 7).
int Monitor(BuildOptions bo, const std::string& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
