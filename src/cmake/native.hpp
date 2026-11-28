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
// The import job's artifact: the jobs it creates.
inline constexpr const char* EdgesFile = "cmake.edges";

bool IsPrimitive(const std::string& kind);  // cmake.configure, cmake.import or cmake.install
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
std::optional<FieldError> Check(const std::string& kind, const cxx::FieldValues& fields, const std::string& task,
                                const std::function<std::string(const std::string&)>& names = {});

std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The import job's result, as its artifact keeps it.
std::string EncodeEdges(const std::vector<ninja::Imported>& edges);

// A job the import job created, and the label it is named by: its edge's
// first output (ENGINE-006).
struct CreatedJob {
    dsl::DeclaredJob job;
    std::string label;
};

// The cmake.edge jobs of an import job, from its encoded result: their
// files are srcdir's, outputs of the configure job or of each other, and
// their ids follow the import job's.
std::variant<std::vector<CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& import, const std::string& encoded);

}  // namespace jolt::cmake::native
