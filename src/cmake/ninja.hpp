// Reading a CMake project's Ninja graph (CMAKE-002): build.ninja and the
// files it includes, and the edges a build of some targets needs, as
// the import job of rule.cmake's native mode makes jobs of them. rule.meson's
// (MESON-002) and rule.ninja's (NINJA-001) import jobs share it.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::cmake::ninja {

// A build edge, with the variables of its rule expanded.
struct Edge {
    std::string rule;
    std::vector<std::string> outputs;           // explicit, then implicit
    std::size_t explicit_outputs = 0;
    std::vector<std::string> inputs;            // explicit, implicit, then order-only
    std::size_t explicit_inputs = 0;
    std::string command;
    std::string description;
    std::string depfile;
    std::string deps;
    std::string msvc_deps_prefix;  // Ninja's msvc_deps_prefix, empty for its default
    std::string dyndep;
    bool generator = false;
    bool phony() const { return rule == "phony"; }
};

struct Graph {
    std::vector<Edge> edges;
    std::vector<std::string> defaults;  // the default statement's targets
};

// Reads a file of the build directory by its path in build.ninja; nothing if
// it doesn't exist.
using ReadFile = std::function<std::optional<std::string>(const std::string& path)>;

// Parses file and the files it includes and subninjas. An error names the
// file, the line and what was expected there.
// windows: $in and $out are quoted as Ninja quotes them there, for the
// command line of a program and not for a shell.
std::variant<Graph, std::string> Parse(const std::string& file, const ReadFile& read, bool windows = false);

// Whether an edge only makes symbolic links to another edge's output: one of
// CMake's cmake -E cmake_symlink_executable and cmake_symlink_library edges,
// which make the links of a target with VERSION or SOVERSION
// (protoc -> protoc-3.21.12.0).
bool MakesLinksOnly(const Edge& e);

// The graph with each edge that only makes links to the output of another
// edge merged into that edge: its outputs follow the edge's, its inputs
// that the edge doesn't produce are read too, and its command runs after
// the edge's, so that the links and their target are made in one job and
// are in one artifact (CMAKE-002, CACHE-004). Paths are compared as
// absolute paths, relative ones below build_dir.
Graph MergeLinkEdges(const Graph& g, const std::string& build_dir);

// A file an imported edge reads or writes.
struct FileRef {
    // workspace: a workspace file that the edge names by its absolute path
    // (NINJA-001 rule 6).
    enum class Kind { source, configured, edge, dependency, workspace };
    Kind kind = Kind::source;
    // Relative to the source or build directory, or to the dependency's
    // staged artifact; empty for that artifact's directory itself. For
    // rule.ninja, a source file is relative to the build directory, and
    // starts with ../ where it is outside it (NINJA-001 rule 6); a
    // workspace file is its absolute path.
    std::string path;
    // For an output of an imported edge: its index; for a file of a
    // dependency's artifact: the index of that artifact in
    // ImportOptions::dependencies.
    std::size_t edge = 0;
    bool operator==(const FileRef&) const = default;
};

// A part of an imported edge's command: text, or the placeholder of a
// program (DSL-008), such as toolchain.cc or host.cmake.
struct CommandPart {
    bool placeholder = false;
    std::string text;
    bool operator==(const CommandPart&) const = default;
};

// An edge that becomes a job (CMAKE-002).
struct Imported {
    std::string label;        // its first output, as build.ninja names it
    std::string description;  // as Ninja shows it
    std::string depfile;      // relative to the build directory, if it has deps = gcc and a depfile
    // Whether it has deps = msvc, with the prefix of the lines of the
    // compiler's output that name the headers it read, empty for msvc's
    // "Note: including file:" (rule.ninja, NINJA-001).
    bool msvc_deps = false;
    std::string msvc_deps_prefix;
    std::vector<std::string> outputs;  // relative to the build directory
    std::vector<FileRef> inputs;
    std::vector<CommandPart> command;
    // Symbolic links the job makes after its command, each by its path
    // relative to the build directory and its target: links the configure
    // job wrote that name one of its outputs (MESON-002 rule 17). Their
    // paths are among outputs.
    std::vector<std::pair<std::string, std::string>> links;
};

struct ImportOptions {
    std::string source_dir;  // where the source and build directories are, fixed
    std::string build_dir;
    std::vector<std::string> targets;  // default_targets if empty
    // Programs commands may name by their absolute paths, with the
    // placeholders that stand for them: the toolchain's, cmake's, ninja's and
    // the task's host programs.
    std::vector<std::pair<std::string, std::string>> programs;
    // Other absolute paths commands may name, as they are: /bin/sh.
    std::vector<std::string> allowed;
    // Where the configure job saw its dependencies' staged artifacts, at
    // paths that are the same on every machine: a path below one is a file
    // of that artifact (CMAKE-002, MESON-002).
    std::vector<std::string> dependencies;
    // The other files of the dependencies' artifacts, as an index of
    // dependencies and a path in it, that a file of one needs when a command
    // runs it: the shared libraries that a program loads (CMAKE-002 rule 6),
    // or, for a shared library, those that it needs. Set, an edge that reads
    // a program of another edge also reads the dependencies' shared libraries
    // that the program and the project's libraries in it are linked with.
    std::function<std::vector<std::pair<std::size_t, std::string>>(std::size_t dependency, const std::string& path)> loads;
    // The targets built if targets is empty: CMake's all.
    std::vector<std::string> default_targets = {"all"};
    // Whether an edge also reads the outputs of the edges before it that its
    // command names, which Meson's link commands need (MESON-002).
    bool command_outputs = false;
    // Whether a file below the build directory is in the configure job's
    // artifact.
    std::function<bool(const std::string& path)> configured;
    // Symbolic links the configure job wrote but left out of its artifact,
    // by their paths relative to the build directory and their targets: each
    // is made by the job of the edge that outputs what it names, directly or
    // through the others, and is one of that job's outputs (MESON-002 rule
    // 17).
    std::vector<std::pair<std::string, std::string>> links;

    // rule.ninja's build file (NINJA-001), whose build directory holds its
    // source files and has no configure job: its name as errors give it,
    // and the source files, by their paths relative to the build directory
    // (with ../ for one outside it): whether such a file exists where the
    // build directory is. Set, a file below the build directory that no
    // edge outputs is a source file, or a missing input, and an output
    // that is a source file is an error. source_dir is then empty.
    std::string file = "build.ninja";
    std::function<bool(const std::string& rel)> source;
    // For rule.ninja, whether a relative path that leaves the build
    // directory (../) names a place a job may read: in the workspace or
    // artifact the build directory is in, and where a job can be shown it
    // (NINJA-001 rule 6). One that doesn't fails the import as an absolute
    // path outside what jobs may read does.
    std::function<bool(const std::string& rel)> readable;
    // The workspaces' directories, below which an absolute path names a
    // workspace file, and the directories below which absolute paths are
    // the toolchain's or the host programs' (NINJA-001 rule 6).
    std::vector<std::string> workspaces;
    std::vector<std::string> allowed_dirs;
    // Where the project installs to (/install), which doesn't exist when an
    // edge runs: a command may name a path below it, as text that it compiles
    // into a program, but an edge has no file there (CMAKE-002 rule 7).
    std::string install_dir;
    // For rule.ninja, whether the execution platform is Windows: then
    // absolute paths are those with a drive letter (C:\) or of the form
    // \\server\share, and on every edge, as on one with deps = msvc, a
    // command's /word that names no existing file or directory is an option
    // (NINJA-001 rule 6). exists says whether an absolute path names a file
    // or directory on the machine that imports; one jobs may read (below the
    // build directory, a workspace, a dependency's staged artifact, the
    // toolchain or a host program) exists too.
    bool windows = false;
    std::function<bool(const std::string& path)> exists;
};

// Whether a command-line token that begins with a slash is an option such as
// /c, /Fo, /I or /showIncludes rather than an absolute path, on an edge with
// deps = msvc or a Windows execution platform (NINJA-001 rule 6): a slash
// and a letter, where neither the token nor its first component (/Fo of
// /Fo../x.obj, /usr of /usr/include) names an existing file or directory.
bool IsSlashOption(const std::string& token, const std::function<bool(const std::string& path)>& exists);
// Whether a path is absolute on a Windows execution platform (NINJA-001
// rule 6): with a drive letter (C:\ or C:/) or of the form \\server\share.
bool IsWindowsAbsolute(const std::string& p);

// Ninja's default targets: those of the default statements, or else every
// output that no edge reads (NINJA-001 rule 12), in the order the file
// names them; the outputs of edges with generator = 1 aren't.
std::vector<std::string> DefaultTargets(const Graph& g, const std::string& build_dir);

// The files the targets (o.targets, or DefaultTargets) stand for, relative
// to the build directory, each once in order: a target an edge outputs,
// and for a phony target, the files its inputs stand for (NINJA-001 rule
// 12).
std::vector<std::string> TargetFiles(const Graph& g, const ImportOptions& o);

// The edges that the targets and the install step need, directly or
// through other edges, in an order where an edge comes after those it reads
// the outputs of; or an error naming the edge and what is wrong with it.
// An edge that only makes links is part of the edge that produces their
// target (MergeLinkEdges), and so is each of o.links.
std::variant<std::vector<Imported>, std::string> Import(const Graph& g, const ImportOptions& o);

}  // namespace jolt::cmake::ninja
