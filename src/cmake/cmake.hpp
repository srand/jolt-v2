// The primitive cmake (CMAKE-001): configures, builds and installs a CMake
// project in one job of three steps, with the job's toolchain, into the
// directory output install/.
#pragma once

#include "cxx/primitives.hpp"

#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::cmake {

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields();

// Its command: the steps configure, build and install, its inputs (every
// file below srcdir), its outputs, and the programs it runs.
std::variant<cxx::Command, std::string> Translate(const cxx::FieldValues& fields, const cxx::Context& ctx);

// What it shares with the primitives of rule.cmake's native mode (CMAKE-002):

// An error unless the toolchain is gcc or clang, naming the task, the
// configuration, the toolchain and the rule, as cmake.
std::optional<std::string> CheckToolchain(const cxx::Context& ctx, const std::string& rule);

// The inputs of the job that reads srcdir: every file below a workspace
// srcdir, which must hold the project file (a CMakeLists.txt, or rule.meson's
// meson.build, MESON-001), or a dependency's directory.
std::variant<std::vector<dsl::Value>, std::string> SourceInputs(const cxx::FieldValues& fields, const cxx::Context& ctx,
                                                                const std::string& project = "CMakeLists.txt");

// The cache entries configure passes, in order, then -D and each of options;
// with prefix_maps, CMAKE_C_FLAGS and CMAKE_CXX_FLAGS hold the prefix maps
// of CXX-001. make is the generator's host program.
// The dependencies' install trees whose lib directories links get with
// LinkDirOption, so that the linker finds the shared libraries that a
// dependency's shared library needs: those the project finds packages in, if
// a dependency is shared (the field shared_deps) and the target has ELF files
// (CMAKE-001 rule 27, MESON-001 rule 24). What is linked doesn't hold them.
inline constexpr const char* LinkDirOption = "-Wl,-rpath-link,";
std::vector<dsl::Value> LinkDirs(const cxx::FieldValues& fields, const std::string& target_os);

std::vector<dsl::Value> CacheEntries(const cxx::FieldValues& fields, const cxx::Context& ctx, const std::string& make, bool prefix_maps);

// The file CacheEntries has CMake read on macOS after its own settings for
// the platform, in the job's temp directory, with its lines; none elsewhere.
// CMake asks sw_vers for macOS' version, which the job can't run (CMAKE-001
// rule 26), and takes the empty answer for a macOS before 10.5, which had no
// rpaths: a shared library's install name would be its path in the job's
// build directory. The file sets what CMake sets for a later macOS; a cache
// entry can't, as CMake sets an empty variable over it.
inline constexpr const char* PlatformFile = "jolt-platform.cmake";
std::vector<std::pair<std::string, std::vector<dsl::Value>>> PlatformFiles(const cxx::Context& ctx);

// The outputs of the install step: install/, install/include/ and the files
// of libs and programs; rule.meson's are the same (MESON-001).
std::variant<std::vector<std::string>, std::string> InstallOutputs(const cxx::FieldValues& fields, const cxx::Context& ctx);

// The job file (pkgconfig::PathFile) that lists the directories Jolt's
// pkg-config searches in the job: install/lib/pkgconfig and
// install/share/pkgconfig of each prefix, an install/ directory of a
// dependency, in order (PKGCONFIG-001); none without prefixes. rule.meson's
// jobs use it too (MESON-001).
std::vector<std::pair<std::string, std::vector<dsl::Value>>> PkgConfigFiles(const std::vector<dsl::Value>& prefixes);

// With pkgconfig (CMAKE-001, MESON-001): the job file that lists its
// modules (pkgconfig::ModulesFile), so that they count in the fingerprint of
// the job that installs the tree, after, with paths, the directories of
// prefixes that Jolt's pkg-config searches (PkgConfigFiles). None without.
std::vector<std::pair<std::string, std::vector<dsl::Value>>> LibrariesFiles(const cxx::FieldValues& fields, const std::vector<dsl::Value>& prefixes,
                                                                            bool paths);

// The commands of the install step, each with its step name, installing the
// build directory build_dir below ${out}.
std::vector<std::pair<std::vector<dsl::Value>, std::string>> InstallSteps(const cxx::FieldValues& fields, const cxx::Context& ctx,
                                                                         const dsl::Value& build_dir);

}  // namespace jolt::cmake
