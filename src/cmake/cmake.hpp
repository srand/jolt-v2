// The primitive cmake (CMAKE-001): configures, builds and installs a CMake
// project in one job of three steps, with the job's toolchain, into the
// directory output install/.
#pragma once

#include "cxx/primitives.hpp"

#include <string>
#include <variant>
#include <vector>

namespace jolt::cmake {

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields();

// Its command: the steps configure, build and install, its inputs (every
// file below srcdir), its outputs, and the programs it runs.
std::variant<cxx::Command, std::string> Translate(const cxx::FieldValues& fields, const cxx::Context& ctx);

}  // namespace jolt::cmake
