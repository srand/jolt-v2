// The workspace block of jolt.workspace (DSL-011).
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// An entry of include = [...] (DSL-022): a directory, as written, relative
// to the workspace root, and where it is written.
struct IncludeEntry {
    std::string dir;
    Pos pos;
};

struct WorkspaceSettings {
    std::optional<std::string> default_config;  // a configuration's name (DSL-005)
    std::vector<std::string> exclude;           // workspace-relative directories discovery doesn't walk
    std::optional<std::string> rules;           // workspace-relative directory of *.rules and *.classes
    std::optional<std::string> ca;              // workspace-relative PEM file (SEC-001)
    std::optional<std::string> cache_url;       // https only
    std::optional<std::string> scheduler_url;   // https only
    std::vector<IncludeEntry> include;          // included workspaces (DSL-022)
    // nix { shell = "<file>" }: the workspace-relative Nix shell of the
    // build's Nix environment (DSL-011, DIST-005).
    std::optional<std::string> nix_shell;
};

// Reads the settings of the single workspace block of a parsed
// jolt.workspace. config blocks are left to DSL-005. Paths are relative to
// the file's directory, as in any recipe: those of an included jolt.workspace
// parsed under its workspace path, such as third_party/lib/jolt.workspace,
// come out relative to the including workspace's root (DSL-022). Include
// entries stay as written, to be checked by the engine.
std::variant<WorkspaceSettings, Error> LoadWorkspaceSettings(const File& f);

}  // namespace jolt::dsl
