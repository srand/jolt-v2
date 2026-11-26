// Named configurations (DSL-005), defined in jolt.workspace.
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

struct Config {
    std::string name;
    Pos pos;
    // Attributes by their dotted name: os, arch, toolchain, toolchain.version, board, ...
    std::map<std::string, Value> attrs;
    std::string exec_os;    // the execution platform; the target's own unless an exec block says otherwise
    std::string exec_arch;
    bool host = false;      // the builtin host configuration
};

// The fixed values of os, arch and toolchain (DSL-013).
const std::vector<std::string>& KnownOses();
const std::vector<std::string>& KnownArches();
const std::vector<std::string>& KnownToolchains();

// The config blocks of a parsed jolt.workspace, by name, checked as DSL-005
// requires.
std::variant<std::map<std::string, Config>, Error> LoadConfigs(const File& workspace);

// The builtin configuration host: the client machine's OS and architecture,
// and its toolchain (DSL-005). On an error, a message saying that no
// toolchain was found.
std::variant<Config, std::string> HostConfig();

}  // namespace jolt::dsl
