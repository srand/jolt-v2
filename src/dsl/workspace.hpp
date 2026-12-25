// The workspace block of jolt.workspace (DSL-011).
#pragma once

#include "dsl/ast.hpp"
#include "dsl/email.hpp"
#include "dsl/source.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// An entry of include = [...]: a directory, as written, relative to the
// workspace root (DSL-022), or a remote include { url = "https://...",
// sha256 = "<hash>" } (DSL-024), and where it is written; with the object
// form { dir = ... } or { url = ..., sha256 = ... }, optionally a namespace
// and the tasks the including workspace sees (DSL-030).
struct IncludeEntry {
    std::string dir;     // empty for a remote include
    std::string url;     // a remote include's https:// URL of a tar or zip archive (DOWNLOAD-001's extensions)
    std::string sha256;  // the archive's SHA-256, 64 lower-case hexadecimal characters
    Pos pos;
    bool has_namespace = false;
    std::string namespace_;  // as written
    Pos namespace_pos;       // where it is written
    // The tasks the including workspace sees, by their names in the
    // included workspace; every task without a list.
    std::optional<std::vector<std::string>> tasks;

    bool IsRemote() const { return !url.empty(); }
};

// The error for an include entry's namespace that isn't parts joined by
// ".", each following DSL-004's rule for a part of a task name, naming it,
// the part and the entry's file and line (DSL-030); nothing for a valid
// namespace or none.
std::optional<Error> CheckNamespace(const std::string& file, const IncludeEntry& e);

// The file name a remote include's url names: the last segment of its path,
// without query or fragment (DSL-024).
std::string RemoteIncludeFilename(const std::string& url);

// A rules directory of rules = "<dir>" or rules = ["<dir>", ...] (DSL-011):
// relative to the workspace root (the including workspace's root, for an
// included jolt.workspace, DSL-022), as written, and where its entry is
// written.
struct RulesEntry {
    std::string dir;      // cleaned: "build/rules" for "./build/rules/"
    std::string written;  // as written
    Pos pos;
};

struct WorkspaceSettings {
    std::optional<std::string> default_config;  // a configuration's name (DSL-005)
    std::vector<std::string> exclude;           // workspace-relative directories discovery doesn't walk
    // The rules directories, of *.rules and *.classes files, each listed
    // once; none for rules = [] or without rules (DSL-011).
    std::vector<RulesEntry> rules;
    std::optional<std::string> ca;              // workspace-relative PEM file (SEC-001)
    std::optional<std::string> cache_url;       // https only
    std::optional<std::string> scheduler_url;   // https only
    std::vector<IncludeEntry> include;          // included workspaces (DSL-022)
    // nix { shell = "<file>" }: the workspace-relative Nix shell of the
    // build's Nix environment (DSL-011, DIST-005).
    std::optional<std::string> nix_shell;
    // host_toolchain = "<name>": the C/C++ toolchain of the builtin
    // configuration host (DSL-011, DSL-005), checked against the
    // workspace's toolchains by HostToolchain (config.hpp); and where it is
    // written.
    std::optional<std::string> host_toolchain;
    Pos host_toolchain_pos;
    // email { to = [...] cc = [...] bcc = [...] when = "..." }: the email
    // report's recipients and when it is sent (DSL-011 rule 11, ENGINE-015
    // rule 13); only the workspace root's count.
    std::optional<EmailBlock> email;
    // audit = true or false: whether the workspace's builds check their
    // jobs for sandbox violations when a build's command line doesn't say
    // (DSL-011 rule 12, SANDBOX-011); only the workspace root's counts.
    std::optional<bool> audit;
};

// Reads the settings of the single workspace block of a parsed
// jolt.workspace. config blocks are left to DSL-005. Paths are relative to
// the file's directory, as in any recipe: those of an included jolt.workspace
// parsed under its workspace path, such as third_party/lib/jolt.workspace,
// come out relative to the including workspace's root (DSL-022). Include
// entries stay as written, to be checked by the engine.
std::variant<WorkspaceSettings, Error> LoadWorkspaceSettings(const File& f);

}  // namespace jolt::dsl
