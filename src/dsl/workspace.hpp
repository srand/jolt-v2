// The workspace block of jolt.workspace (DSL-011).
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

struct WorkspaceSettings {
    std::optional<std::string> default_config;  // a configuration's name (DSL-005)
    std::vector<std::string> exclude;           // workspace-relative directories discovery doesn't walk
    std::optional<std::string> rules;           // workspace-relative directory of *.rules and *.classes
    std::optional<std::string> ca;              // workspace-relative PEM file (SEC-001)
    std::optional<std::string> cache_url;       // https only
    std::optional<std::string> scheduler_url;   // https only
};

// Reads the settings of the single workspace block of a parsed
// jolt.workspace. config blocks are left to DSL-005.
std::variant<WorkspaceSettings, Error> LoadWorkspaceSettings(const File& f);

}  // namespace jolt::dsl
