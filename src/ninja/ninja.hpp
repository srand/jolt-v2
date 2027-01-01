// The primitives of rule.ninja (NINJA-001), which builds a Ninja build file
// that rule.cmake or rule.meson doesn't generate: ninja.import, which Jolt
// runs itself (ADR-0004), reading the file and creating one ninja.edge job
// per edge the targets need, or, with opaque = true, one job of the kind
// ninja that runs Ninja over the whole file. They share rule.cmake's Ninja
// import (src/cmake/ninja.hpp) and its fixed build directory
// (src/cmake/native.hpp): the build directory is the file's directory, its
// files that no edge outputs are the source files, and the edges write
// their outputs below it in their own output directories.
#pragma once

#include "cmake/native.hpp"
#include "cmake/ninja.hpp"
#include "cxx/primitives.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::ninja {

bool IsPrimitive(const std::string& kind);  // ninja.import; ninja and ninja.edge are only created
// The jobs an import job creates: ninja.edge, or ninja with opaque = true.
bool IsCreated(const std::string& kind);
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The import job's artifact.
inline constexpr const char* EdgesFile = "ninja.edges";
// What the import job's outputs stand for once it has created its jobs
// (NINJA-001 rule 12): FilesOutput the files of the targets, in order, and
// a path below OutDir the output of the created job that writes it.
inline constexpr const char* FilesOutput = "ninja.files";
inline constexpr const char* OutDir = "build/";

// The import job's result: the edges it imports, or none with opaque =
// true, and the targets' files, relative to the build directory. A file of
// a dependency's artifact (FileRef::Kind::dependency) is by the absolute
// path where jobs see it staged.
struct Result {
    bool opaque = false;
    std::vector<cmake::ninja::Imported> edges;
    std::vector<std::string> files;
    // The directory tree the build file's relative paths reach, relative to
    // the build directory: empty for the build directory itself, or "..",
    // "../.." and so on (NINJA-001 rule 9).
    std::string tree;
};
std::string Encode(const Result& r);
std::variant<Result, std::string> Decode(const std::string& text);

// The build directory: where the import job's file is, as a directory
// value: a workspace directory, or a directory of the output of the job
// that generates the file or of a dependency's artifact (ending with "/").
dsl::Value BuildDirOf(const dsl::Value& file);
// A path relative to the build directory, possibly with ../ (NINJA-001
// rule 6), as a value where the build directory is; nothing if it leaves
// the workspace or the artifact the build directory is in.
std::optional<dsl::Value> SourceAt(const dsl::Value& build_dir, const std::string& rel);
// The directory tree that the build file's relative paths reach (NINJA-001
// rule 9), relative to the build directory: the nearest directory that
// holds the build directory and every path its edges name, in their files
// or their commands, through ../ or by an absolute path into the workspace
// or artifact the build directory is in ("" if none leaves the build
// directory, ".." for build reading ../src/a.c or compiling with -I../inc).
// roots: the absolute paths that name that workspace's or artifact's root,
// as the build file may name it: the workspace's directory, and JobRoot,
// where jobs see it.
std::string ReachedTree(const cmake::ninja::Graph& g, const dsl::Value& build_dir, const std::vector<std::string>& roots = {});
// That tree, as a directory value where the build directory is: a
// workspace directory ("." for the workspace's root), or a directory of
// the artifact ("" for its root, otherwise ending with "/").
dsl::Value TreeOf(const dsl::Value& build_dir, const std::string& tree);
// Where a job sees the workspace or the artifact that holds its build
// directory: mirrored below JobRoot, by the paths there, so that a ../
// path from the build directory names in the job what it names where the
// build directory is (NINJA-001 rules 3 and 6), at a path that is the same
// on every machine (rule 10).
inline constexpr const char* JobRoot = "/jolt/ninja";
// Where a job sees a file at that path of the workspace or artifact.
std::string JobPath(const std::string& text);
// Where a job sees the build directory.
std::string JobBuildDir(const dsl::Value& build_dir);

// The text of a build file that a job generated on macOS, where it saw its
// dependencies' artifacts in its own directory of the local cache,
// <cache>/jobs/<job>/deps (SANDBOX-001 rule 18): with those paths as the
// ones below /jolt/deps, where the jobs that read it see them.
std::string StagedPaths(std::string text);

// A file or directory of a dependency's artifact, by the path where jobs
// see it staged, below /jolt/deps (NINJA-001 rule 6): the value that names
// it in that artifact, or nothing if no dependency's artifact holds it.
using Dependency = std::function<std::optional<dsl::Value>(const std::string& staged)>;

// The jobs of an import job, from its encoded result; windows: the
// execution platform runs a command line as it is, without /bin/sh
// (NINJA-001 rule 7).
// A job that reads a file of a dependency's artifact reads it from that
// artifact (dependency), and lists it in its field dependencies.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& import, const std::string& encoded, bool windows,
                                                                              const Dependency& dependency = nullptr);

}  // namespace jolt::ninja
