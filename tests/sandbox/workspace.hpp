// The fixture of the tests that build a workspace of their own, with a cache
// of its own.
#pragma once

#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>

#include <algorithm>
#include <cerrno>
#include <format>
#include <regex>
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

#if defined(__APPLE__)
inline constexpr bool OnMacOS = true;
#else
inline constexpr bool OnMacOS = false;
#endif

// What opening a file that a job can't see fails with: it looks as if it
// didn't exist; on macOS it isn't permitted (SANDBOX-001 rule 14).
inline constexpr int HiddenErrno = OnMacOS ? EPERM : ENOENT;

// The file of a shared library that a test's configuration makes.
inline std::string SharedName(const std::string& stem) { return stem + (OnMacOS ? ".dylib" : ".so"); }

// A workspace's configurations for Linux as ones for the machine that runs
// the tests, on macOS, whose toolchain builds nothing for Linux. Their names
// stay.
inline std::string OfThisMachine(std::string text) {
#if defined(__APPLE__)
    // Block by block: a configuration for Windows keeps its architecture.
    std::string out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find("\n}", at), text.size());
        std::string block = text.substr(at, end - at);
        const std::regex os(R"re((\bos\s*=\s*)"linux")re"), arch(R"re((\barch\s*=\s*)"amd64")re");
        if (std::smatch m; std::regex_search(block, m, os)) {
            // One for Windows may have its exec block for Linux.
            const auto from = static_cast<std::size_t>(m.position());
            block = block.substr(0, from) + std::regex_replace(std::regex_replace(block.substr(from), os, "$1\"macos\""), arch, "$1\"arm64\"");
        }
        out += block + text.substr(end, 2);
        at = end + 2;
    }
    return out;
#endif
    return text;
}

// text with <sys/epoll.h>, the header that the tests of checks look for, and
// <sys/event.h>, the one they don't find, in each other's place on macOS,
// which has the second. Twice gives text again: what a test writes, and what
// it then reads of Jolt's output.
inline std::string PollHeaders(std::string text) {
    if (!OnMacOS) return text;
    const std::string a = "sys/epoll.h", b = "sys/event.h";
    for (std::size_t at = 0; (at = text.find("sys/e", at)) != std::string::npos; at += a.size()) {
        if (text.compare(at, a.size(), a) == 0) text.replace(at, a.size(), b);
        else if (text.compare(at, b.size(), b) == 0) text.replace(at, b.size(), a);
    }
    return text;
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

    void write(const std::string& rel, const std::string& text) {
        if (rel.ends_with("jolt.workspace")) {
            if (rel == "jolt.workspace") workspace_ = text;
            WriteFile(Join(ws, rel), keep_ ? text : OfThisMachine(text));
            return;
        }
        WriteFile(Join(ws, rel), text);
    }

    // For a test of what Jolt does for Linux: its configurations stay as
    // they are written, on macOS too, the one already written included.
    void keepConfigs() {
        keep_ = true;
        if (!workspace_.empty()) write("jolt.workspace", std::string(workspace_));
    }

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

private:
    bool keep_ = false;      // keepConfigs
    std::string workspace_;  // jolt.workspace as the test wrote it
};

}  // namespace jolt::testing
