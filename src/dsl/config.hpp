// Named configurations (DSL-005), defined in jolt.workspace, and the
// toolchains they name (DSL-023).
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"
#include "dsl/value.hpp"

#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// A toolchain definition of a *.rules file (DSL-023):
// toolchain <name> : <base> { version = "13"  cxx = "..."  task = <task> }.
struct ToolchainDef {
    std::string name;
    std::string base;
    std::string file;
    Pos pos;
    Pos base_pos;
    struct Setting {
        std::string value;
        Pos pos;
        // A list setting's entries and their positions: a java toolchain's
        // artifacts, boms and exclusions (JAVA-001 rule 4), and a dotnet
        // toolchain's packages (DOTNET-001 rule 5), which is_list marks.
        std::vector<std::string> list;
        std::vector<Pos> list_pos;
        bool is_list = false;
    };
    // version, cc, cxx, cl, clang_tidy, task, target, packages, modules,
    // artifacts, boms, exclusions, repository, target_framework, source and
    // lock, as set
    std::map<std::string, Setting> settings;
};

// A toolchain, builtin or defined, with the settings it inherits from its
// bases (DSL-023).
struct Toolchain {
    std::string name;     // as configurations name it
    std::string kind;     // gcc, clang, msvc, go, rust, zig, python, perl, java, dotnet or node: its builtin root's
    std::string version;  // the version a machine toolchain must match, empty if unset
    std::string cc, cxx, cl;  // driver paths to use instead of looking them up on PATH, empty if unset
    // gcc and clang: the clang-tidy that rule.cxx.tidy runs (CXX-010), empty
    // if unset.
    std::string clang_tidy;
    std::string task;     // the task whose export toolchain provides it (DSL-016), empty if unset
    std::string target;   // a rust toolchain's Rust target triple (RUST-001) or a zig one's Zig target triple (ZIG-001), empty if unset
    // A python toolchain's packages file (PYTHON-001): its workspace path,
    // and the file and position of the setting, empty if unset.
    std::string packages;
    std::string packages_file;
    Pos packages_pos;
    // A perl toolchain's modules file (PERL-001 rule 4): its workspace
    // path, and the file and position of the setting, empty if unset.
    std::string modules;
    std::string modules_file;
    Pos modules_pos;
    // A java toolchain's Maven artifacts (JAVA-001 rule 4): the entries of
    // artifacts, boms and exclusions with their positions, its repository
    // (the default one if unset, with its position empty), and its lock
    // file's workspace path, with the file and position of each setting.
    struct Entries {
        std::vector<std::string> list;
        std::vector<Pos> pos;
        std::string file;  // where they are set
        Pos at;            // of the setting
    };
    Entries artifacts, boms, exclusions;
    std::string repository;
    std::string repository_file;
    Pos repository_pos;
    std::string lock;
    std::string lock_file;
    Pos lock_pos;
    // A dotnet toolchain's NuGet packages, as written (<id>/<version>), its
    // target framework, the source of its packages, and its lock file (lock
    // above), each with the file and position of the setting (DOTNET-001
    // rule 5); empty if unset.
    struct DotnetSetting {
        std::string file;
        Pos pos;
    };
    std::vector<std::string> nuget_packages;
    DotnetSetting nuget_packages_at;
    std::string target_framework;
    DotnetSetting target_framework_at;
    std::string source;
    DotnetSetting source_at;
    DotnetSetting lock_at;
    std::string file;     // where it is defined, empty for a builtin one
    Pos pos;
    // C/C++ for gcc, clang and msvc; go for go; rust for rust; zig for zig;
    // python for python; perl for perl; java for java; dotnet for dotnet;
    // node for node.
    std::string Language() const {
        return kind == "go" || kind == "rust" || kind == "zig" || kind == "python" || kind == "perl" || kind == "java" || kind == "dotnet" ||
                       kind == "node"
                   ? kind
                   : "C/C++";
    }
};

// The toolchains a workspace's configurations can name, by name.
using Toolchains = std::map<std::string, Toolchain>;

// The builtin toolchains: gcc, clang, msvc, go, rust, zig, python, perl, java, dotnet and node (DSL-023).
const Toolchains& BuiltinToolchains();

// The builtin toolchains and the definitions of a workspace's rules, their
// bases resolved and their settings checked (DSL-023).
std::variant<Toolchains, Error> ResolveToolchains(const std::vector<ToolchainDef>& defs);

// Whether a toolchain's version, as a definition sets it, matches the
// version a driver reports: equal, or a prefix of it that ends before a
// dot, so "13" matches "13.2.0" but not "130.1"; every version matches an
// empty one (DSL-023, DIST-001).
bool ToolchainVersionMatches(const std::string& wanted, const std::string& found);

struct Config {
    std::string name;
    Pos pos;
    // Attributes by their dotted name: os, arch, toolchain, sysroot, board, ...
    // toolchain is the kind of its C/C++ toolchain, if it names one: gcc,
    // clang or msvc (DSL-013).
    std::map<std::string, Value> attrs;
    // The toolchains it names, at most one of each language (DSL-005).
    std::vector<Toolchain> toolchains;
    std::string exec_os;    // the execution platform; the target's own unless an exec block says otherwise
    std::string exec_arch;
    bool host = false;      // the builtin host configuration
    // root = task <task>[@<config>] (SANDBOX-008): the task whose image's
    // root file system its jobs run in, and the configuration that task is
    // built in, "host" unless an @<config> names another.
    struct Root {
        std::string task;
        std::string config;
        Pos pos;  // of the root line
    };
    std::optional<Root> root;
    // use preset.<name> lines (DSL-027): the presets whose values every task
    // instance built in it gets, in the order of the lines; and those of its
    // exec block, which its execution platform <name>.exec gets instead.
    // They aren't attributes (DSL-006).
    struct PresetUse {
        std::string name;
        std::string file;  // jolt.workspace
        Pos pos;           // of the use line
        bool final_ = false;  // use final preset.<name> (DSL-027 rule 11)
    };
    std::vector<PresetUse> presets;
    std::vector<PresetUse> exec_presets;

    // Its C/C++ toolchain, its go toolchain, or its rust toolchain; null if
    // it names none.
    const Toolchain* CxxToolchain() const;
    const Toolchain* GoToolchain() const;
    const Toolchain* RustToolchain() const;
    const Toolchain* ZigToolchain() const;     // ZIG-001
    const Toolchain* PythonToolchain() const;  // PYTHON-001
    const Toolchain* PerlToolchain() const;    // PERL-001
    const Toolchain* JavaToolchain() const;    // JAVA-001
    const Toolchain* DotnetToolchain() const;  // DOTNET-001
    const Toolchain* NodeToolchain() const;    // NODE-001
    // The perl toolchain its jobs that use perl use: the one it names, or
    // the builtin perl if it names none (PERL-001 rule 11).
    const Toolchain& PerlToolchainOrBuiltin() const;
};

// The fixed values of os, arch and config.toolchain (DSL-013).
const std::vector<std::string>& KnownOses();
const std::vector<std::string>& KnownArches();
const std::vector<std::string>& KnownToolchains();

// The config blocks of a parsed jolt.workspace, by name, checked as DSL-005
// requires, naming the builtin toolchains or those of the workspace's rules
// (DSL-023).
std::variant<std::map<std::string, Config>, Error> LoadConfigs(const File& workspace, const Toolchains& toolchains = BuiltinToolchains());

// The builtin configuration host: the client machine's OS and architecture,
// and its toolchain (DSL-005). On an error, a message saying that no
// toolchain was found. The toolchain is found on this process's PATH, or on
// path, the PATH of the build's Nix environment (DIST-005).
std::variant<Config, std::string> HostConfig();
std::variant<Config, std::string> HostConfig(const std::string& path);

// The builtin configuration host with the toolchain jolt.workspace names
// with host_toolchain (DSL-011, DSL-005), instead of the one found on PATH.
Config HostConfig(const Toolchain& named);

// The toolchain that host_toolchain names (DSL-011), of the toolchains of
// the workspace (DSL-023): none if the setting is absent; an error naming
// the name and its location in file if it names no toolchain, or one that
// isn't C/C++.
std::variant<std::optional<Toolchain>, Error> HostToolchain(const std::optional<std::string>& name, const Pos& pos, const std::string& file,
                                                            const Toolchains& toolchains);

}  // namespace jolt::dsl
