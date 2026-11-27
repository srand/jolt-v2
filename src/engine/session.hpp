// One jolt build: find the workspace, discover and parse its recipes, and
// instantiate the requested tasks and their dependencies (ENGINE-001,
// ENGINE-002, ENGINE-003).
#pragma once

#include "dsl/rules.hpp"
#include "engine/build.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace jolt::engine {

struct SessionOptions {
    std::filesystem::path cwd;
    std::vector<std::string> requests;  // as on the command line: lib:debug=true@linux-amd64-gcc
    bool keep_going = false;
    bool force = false;  // jolt build --force: the requested task instances' jobs miss the cache (ENGINE-007)
    std::string salt;    // jolt build --salt: in every job's fingerprint (ENGINE-008)
    // Called before a recipe is parsed, with its workspace path; for tests.
    std::function<void(const std::string&)> before_parse;
    // Where ENGINE-006's lines and job output go; nowhere if empty.
    std::function<void(const std::string&)> print;
    // The local cache; its default location if empty (CACHE-001).
    std::filesystem::path cache_dir;
    // Whether declared jobs are looked up and run; tests of evaluation turn
    // it off.
    bool run_jobs = true;
    // The CPU limit and where it is shared; the machine's and its default
    // place if unset (ENGINE-005).
    std::optional<int> cpus;
    std::filesystem::path cpu_slots_dir;
};

struct InstanceInfo {
    std::string name;                // lib:debug=false@linux-amd64-gcc
    std::string task;
    std::string config;
    std::vector<std::string> deps;   // names of the task instances it requires, in order
    std::vector<dsl::DeclaredJob> jobs;  // the jobs its rules declare (DSL-008)
    std::vector<std::string> env;        // environment variables passed into its jobs (DSL-003)
    std::vector<std::string> fingerprints;  // of its jobs, in the order of jobs, once they ran or hit
};

struct SessionResult {
    // 0 succeeded, 1 failed, 2 an error before the build started (ENGINE-003).
    int exit_code = 0;
    // Errors to show: the one that stopped the build from starting, or those
    // of the failed jobs, in the order the jobs were added.
    std::vector<std::string> errors;
    Report report;
    std::vector<JobInfo> jobs;
    std::vector<InstanceInfo> instances;  // sorted by name
    std::vector<std::string> notes;       // informational lines, such as the toolchain host chose
};

SessionResult RunSession(const SessionOptions& opts);

}  // namespace jolt::engine
