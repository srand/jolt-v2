// The fixture of the tests that build a workspace of their own, with a cache
// of its own.
#pragma once

#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>

#include <format>
#include <string>
#include <utility>
#include <vector>

namespace jolt::testing {

// A directory of the running test, that doesn't exist yet:
// ~/.cache/jolt-tests/<prefix><pid>-<test>. Not under /tmp, which the
// sandbox mounts over (see SandboxTest).
inline std::string FreshDir(const std::string& prefix) {
    std::string home(gopp::os::Getenv("HOME").view());
    std::string dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                           std::format("{}{}-{}", prefix, gopp::os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name()));
    RemoveAll(dir);
    return dir;
}

class WorkspaceTest : public ::testing::Test {
protected:
    // base is the test's directory, with ws, the workspace, and cache below
    // it; "" until makeWorkspace, which a SetUp that skips doesn't reach.
    std::string base, ws, cache;
    std::string printed;  // what the last run's build printed

    void makeWorkspace(const std::string& prefix) {
        base = FreshDir(prefix);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
    }

    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    // Builds the requests; only evaluates them without jobs.
    engine::SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        engine::SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return engine::RunSession(o);
    }

    // The errors of a build, a SessionResult, or of an inspection.
    static std::string errors(const auto& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }

    // The task instance of a name, <task>[:<params>]@<config>; nullptr if the
    // result has none.
    static const engine::InstanceInfo* instance(const engine::SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
};

}  // namespace jolt::testing
