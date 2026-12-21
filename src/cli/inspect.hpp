// jolt inspect (ENGINE-009): a task's parameters, dependencies, jobs and
// fingerprints, as text or as JSON (contracts/inspect.schema.json).
#pragma once

#include <gopp/io.hpp>

#include <string>

namespace jolt::cli {

struct InspectOptions {
    std::string request;     // <task>[:<param>=<value>[,<param>=<value>...]][@<config>]
    int verbosity = 0;       // -v: jobs by kind and name; -vv: everything (ENGINE-006)
    std::string salt;        // --salt (ENGINE-008)
    bool json = false;       // --json
    // -d, --default <task>:<param>=<value>[,...] (DSL-004): each option as
    // given, as "-d lib:debug=true", and its argument.
    std::vector<std::pair<std::string, std::string>> defaults;
    bool exits_after = false;  // the process exits after it (engine::SessionOptions::exits_after)
};

// Runs jolt inspect from directory cwd. Returns the exit code, as jolt build
// does (ENGINE-003).
int Inspect(const InspectOptions& opts, const std::string& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
