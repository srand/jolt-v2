// The primitives of rule.meson: meson, which configures, builds and installs
// a Meson project in one opaque job of three steps (MESON-001), and those of
// its native mode, its default (MESON-002): meson.configure, which writes the
// project's Ninja graph; meson.import, which Jolt runs itself, creating one
// meson.edge job per edge of the graph that the build needs (ADR-0004); and
// meson.install. They share rule.cmake's Ninja import, the jobs it creates
// and its install outputs (src/cmake/).
#pragma once

#include "cmake/ninja.hpp"
#include "cxx/primitives.hpp"

#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::meson {

// The native file that gives Meson the toolchain's compilers and archiver.
// The opaque job writes it in its temp directory, the configure job in its
// build directory, so that the import job knows the paths at which the
// machine that configured found the toolchain (MESON-002).
inline constexpr const char* NativeFile = "jolt-native.ini";

// The placeholder of the interpreter that meson's #! line names (MESON-001,
// MESON-002), which commands of the Ninja graph may run.
inline constexpr const char* InterpreterPlaceholder = "host.meson.interpreter";

bool IsPrimitive(const std::string& kind);  // meson, meson.configure, meson.import or meson.install
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// An error unless the toolchain is gcc or clang and the configuration
// builds for its execution platform's os and arch (MESON-001).
std::optional<std::string> CheckPlatform(const cxx::Context& ctx);

// The settings configure passes, in order, after options replaced those
// they name, then the other entries of options as -D<entry>. With
// prefix_maps, c_args and cpp_args hold the prefix maps of CXX-001.
// native_file is where configure finds NativeFile.
std::vector<dsl::Value> Settings(const cxx::FieldValues& fields, const dsl::Value& native_file, bool prefix_maps);

// The lines of NativeFile.
std::vector<dsl::Value> NativeFileLines(const cxx::Context& ctx);

// The programs, by their paths on the machine that configured, that the
// commands of the graph name, with their placeholders: the toolchain's, as
// NativeFile names them, and meson and its interpreter, as Meson's
// regenerate edge runs them.
std::vector<std::pair<std::string, std::string>> ConfiguredPrograms(const std::string& native_file, const cmake::ninja::Graph& g);

}  // namespace jolt::meson
