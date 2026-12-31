// The primitives of rule.cmake's native mode, cmake.opaque = false, its
// default (CMAKE-002): cmake.configure, which writes a CMake project's Ninja
// graph; cmake.import, which Jolt runs itself, creating one cmake.edge job
// per edge of the graph that the build needs (ADR-0004); and cmake.install,
// which installs the project.
#pragma once

#include "cmake/ninja.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::cmake::native {

// Where the source and build directories are in the sandbox of each of its
// jobs, the same on every machine.
inline constexpr const char* SourceDir = "/jolt/src";
inline constexpr const char* BuildDir = "/jolt/build";
// Where the configure job sees its dependencies' staged artifacts, and the
// jobs it creates read them: deps/<config>/<task>/<artifact>/<path> below
// it (CXX-001), the same on every machine (CMAKE-002, MESON-002).
inline constexpr const char* DepsDir = "/jolt/deps";
// Where the jobs of rule.cmake and rule.meson see path, one of these or below
// it, or another of their own directories (SANDBOX-001 rule 18): there, but on
// Windows on their drive J:, which is each job's own (SANDBOX-002 rule 15).
// What such a job writes, as its build.ninja, names it so.
std::string Seen(const std::string& path);
// The import job's artifact: the jobs it creates.
inline constexpr const char* EdgesFile = "cmake.edges";

bool IsPrimitive(const std::string& kind);  // cmake.configure, cmake.import or cmake.install

// What rule.cmake's native mode shares with rule.meson's (MESON-002), whose
// primitives are meson.configure, meson.import and meson.install, and whose
// import job creates meson.edge jobs:
// rule.ninja's import job and the jobs it creates (NINJA-001) are too.
bool IsImport(const std::string& kind);  // cmake.import, meson.import or ninja.import
bool IsEdge(const std::string& kind);    // cmake.edge, meson.edge or ninja.edge
// A job whose source and build directories are at their fixed paths: the
// configure, install and edge jobs, rule.autotools's two jobs
// (AUTOTOOLS-001) and rule.ninja's opaque job (NINJA-001).
bool IsNative(const std::string& kind);
// The import job's artifact, by its kind: cmake.edges or meson.edges.
std::string EdgesFileOf(const std::string& kind);
// The file a project's srcdir holds: CMakeLists.txt or meson.build.
std::string ProjectFileOf(const std::string& kind);
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// A job's fields checked where the task sets them: a cmake.configure job's
// generator is Ninja (CMAKE-001). names gives the name messages call a field
// by: the rule param that sets it, as cmake.generator; by default the
// field's own.
// Also, for the job of rule.cmake, rule.meson or rule.autotools that
// installs the tree (cmake, cmake.install, meson, meson.install,
// autotools.build), CheckLibraries.
std::optional<FieldError> Check(const std::string& kind, const cxx::FieldValues& fields, const std::string& task,
                                const std::function<std::string(const std::string&)>& names = {});

// Whether what a job that configures a project was denied is what CMake
// tries by itself on macOS (CMAKE-001 rule 26): to run sw_vers, xcrun,
// xcode-select or Homebrew's brew, or to list a directory above one of
// places, the project's source and build directories. access is a
// sandbox::Violation's.
bool IsMacCheck(const std::string& access, const std::string& target, const std::vector<std::string>& places);

// With pkgconfig set, the task's libraries come from its modules
// (CMAKE-001, MESON-001): libs mustn't be set too, and shared libraries
// aren't supported yet. The error is the field pkgconfig's.
std::optional<FieldError> CheckLibraries(const cxx::FieldValues& fields, const std::string& task,
                                         const std::function<std::string(const std::string&)>& names = {});

std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The result of an import job of this kind, as its artifact keeps it.
std::string EncodeEdges(const std::string& kind, const std::vector<ninja::Imported>& edges);

// A job the import job created, and the label it is named by: its edge's
// first output (ENGINE-006).
struct CreatedJob {
    dsl::DeclaredJob job;
    std::string label;
    // A job of rule.ninja: those of its outputs that are files of the
    // task's files artifact, each with its place in it (NINJA-001 rule 12).
    std::vector<std::pair<std::size_t, std::string>> files;
};

// The dependencies' install trees that an import job reads, if one of them is
// shared (the field shared_deps): it finds the shared libraries that their
// programs load (CMAKE-002 rule 6, MESON-002 rule 6).
std::vector<dsl::Value> SharedDependencies(const cxx::FieldValues& fields);

// The cmake.edge or meson.edge jobs of an import job, from its encoded
// result: their files are srcdir's, outputs of the configure job or of each
// other, or files of the dependencies' artifacts in its prefix_path, and
// their ids follow the import job's. windows: they run on Windows, a command
// line as it is and not by a shell (CMAKE-002).
std::variant<std::vector<CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& import, const std::string& encoded, bool windows = false);

}  // namespace jolt::cmake::native
