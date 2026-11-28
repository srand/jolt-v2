// jolt inspect (ENGINE-009).
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

const char* libBuild = R"(# The network library.
task lib {
  # Build with assertions.
  param debug: bool = false
  param backend: string in ["epoll", "uring"]
  use rule.cxx.library
  requires    = [private zlib]
  cxx.sources = ["a.cpp"]
  cxx.headers = ["x.h"]
}
)";

class InspectTest : public ::testing::Test {
protected:
    fs::path ws, cache;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("inspect-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("lib/jolt.build", libBuild);
        write("lib/x.h", "#pragma once\nint x();\n");
        write("lib/a.cpp", "#include \"x.h\"\nint a() { return 1; }\n");
        write("zlib/jolt.build", "task zlib {\n  use rule.cxx.library\n  cxx.sources = [\"z.cpp\"]\n}\n");
        write("zlib/z.cpp", "int z() { return 0; }\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    InspectResult inspect(const std::string& request, InspectLevel level = InspectLevel::debug, std::string salt = {}) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.salt = std::move(salt);
        return InspectTask(o, request, level);
    }
    SessionResult build(const std::string& request, std::string salt = {}) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = {request};
        o.salt = std::move(salt);
        return RunSession(o);
    }
    static std::string errors(const InspectResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const Inspection::Param* param(const Inspection& in, const std::string& name) {
        for (const auto& p : in.params) {
            if (p.name == name) return &p;
        }
        return nullptr;
    }
    static std::map<std::string, std::string> fingerprints(const SessionResult& r, const std::string& instance) {
        std::map<std::string, std::string> out;
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) out[i.jobs[k].outputs.at(0)] = i.fingerprints[k];
        }
        return out;
    }
    static std::map<std::string, std::string> fingerprints(const Inspection& in) {
        std::map<std::string, std::string> out;
        for (const auto& j : in.jobs) out[j.outputs.at(0)] = j.fingerprint.value_or("");
        return out;
    }
    // jolt inspect through the command line, from the workspace.
    std::pair<int, std::string> cli(std::vector<std::string> args) {
        gopp::bytes::Buffer out, err;
        args.insert(args.begin(), "inspect");
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        return {code, out.String().str() + err.String().str()};
    }
};

}  // namespace

TEST_F(InspectTest, ENGINE009_S01_ParametersAllowedValuesAndDocumentation) {
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    const Inspection& in = *r.inspection;
    EXPECT_EQ(in.task, "lib");
    EXPECT_EQ(in.doc, "The network library.");
    EXPECT_EQ(in.file, "lib/jolt.build");
    EXPECT_EQ(in.line, 2);
    const auto* debug = param(in, "debug");
    ASSERT_TRUE(debug);
    EXPECT_EQ(debug->type, "bool");
    EXPECT_EQ(debug->doc, "Build with assertions.");
    ASSERT_TRUE(debug->value);
    EXPECT_EQ(*debug->value, jolt::dsl::Value::Bool(false));
    EXPECT_TRUE(debug->is_default);
    const auto* backend = param(in, "backend");
    ASSERT_TRUE(backend && backend->allowed && backend->value);
    EXPECT_EQ(backend->allowed->items, (std::vector<jolt::dsl::Value>{jolt::dsl::Value::String("epoll"), jolt::dsl::Value::String("uring")}));
    EXPECT_EQ(*backend->value, jolt::dsl::Value::String("epoll"));
    EXPECT_FALSE(backend->is_default);
}

TEST_F(InspectTest, ENGINE009_S02_AnUnboundParameterWithoutADefault) {
    auto r = inspect("lib", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    EXPECT_EQ(r.inspection->params.size(), 2u);
    EXPECT_EQ(r.inspection->unbound, std::vector<std::string>{"backend"});
    EXPECT_FALSE(r.inspection->has_instance);
    auto [code, text] = cli({"lib"});
    EXPECT_EQ(code, 0);
    EXPECT_NE(text.find("Set backend to show"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S03_DependenciesConfigurationAndRules) {
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection& in = *r.inspection;
    EXPECT_EQ(in.config, "linux-amd64-gcc");
    ASSERT_EQ(in.deps.size(), 1u);
    EXPECT_EQ(in.deps[0].instance, "zlib@linux-amd64-gcc");
    EXPECT_TRUE(in.deps[0].private_);
    EXPECT_EQ(in.rules, std::vector<std::string>{"cxx.library"});
    ASSERT_TRUE(in.artifacts.contains("headers"));
    EXPECT_EQ(in.artifacts.at("headers").at("files").items, std::vector<jolt::dsl::Value>{jolt::dsl::Value::Path("lib/x.h")});
}

TEST_F(InspectTest, ENGINE009_S04_TheDebugLevelShowsJobsFingerprintsAndCacheStatus) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto b = build("lib:backend=epoll");
    ASSERT_EQ(b.exit_code, 0);
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection& in = *r.inspection;
    ASSERT_EQ(in.jobs.size(), 2u);
    EXPECT_EQ(fingerprints(in), fingerprints(b, "lib:debug=false:backend=epoll@linux-amd64-gcc"));
    for (const auto& j : in.jobs) {
        EXPECT_TRUE(j.cached) << j.name;
        EXPECT_FALSE(j.command.empty()) << j.name;
    }
}

TEST_F(InspectTest, ENGINE009_S05_TheDebugLevelsInfluencesExplainAFingerprint) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    ASSERT_EQ(build("lib:backend=epoll").exit_code, 0);
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection::Job* compile = nullptr;
    const Inspection::Job* archive = nullptr;
    for (const auto& j : r.inspection->jobs) {
        if (j.kind == "cxx.compile") compile = &j;
        if (j.kind == "cxx.archive") archive = &j;
    }
    ASSERT_TRUE(compile && archive && compile->influences && archive->influences);
    ASSERT_EQ(compile->influences->inputs.size(), 1u);
    EXPECT_EQ(compile->influences->inputs[0].path, "lib/a.cpp");
    EXPECT_EQ(compile->influences->candidate_headers, std::vector<std::string>{"lib/x.h"});
    ASSERT_EQ(compile->include_record.size(), 1u);
    EXPECT_EQ(compile->include_record[0].path, "lib/x.h");
    EXPECT_TRUE(compile->base);
    // The archive's input a.cpp.o comes from the compile's fingerprint.
    ASSERT_EQ(archive->influences->generated.size(), 1u);
    EXPECT_EQ(jolt::ident::Hex(archive->influences->generated[0].producer), *compile->fingerprint);
    auto [code, text] = cli({"-vv", "lib:backend=epoll"});
    EXPECT_EQ(code, 0);
    // (The command line uses the default local cache, so only what doesn't
    // depend on this test's cache is checked here.)
    EXPECT_NE(text.find("candidate       lib/x.h"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S06_ACompileThatMustRunBeforeItsFingerprintIsKnown) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    ASSERT_EQ(build("lib:backend=epoll").exit_code, 0);
    write("lib/x.h", "#pragma once\nint x(int);\n");
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& j : r.inspection->jobs) {
        EXPECT_FALSE(j.fingerprint) << j.name;
        EXPECT_FALSE(j.waits_for.empty()) << j.name;
    }
}

TEST_F(InspectTest, ENGINE009_S07_SaltedFingerprints) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto b = build("lib:backend=epoll", "2026-11");
    ASSERT_EQ(b.exit_code, 0);
    auto r = inspect("lib:backend=epoll", InspectLevel::debug, "2026-11");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(fingerprints(*r.inspection), fingerprints(b, "lib:debug=false:backend=epoll@linux-amd64-gcc"));
    for (const auto& j : r.inspection->jobs) EXPECT_TRUE(j.cached) << j.name;
    // -s selects the debug level without -vv.
    auto [code, text] = cli({"-s", "2026-11", "lib:backend=epoll"});
    EXPECT_EQ(code, 0) << text;
    EXPECT_NE(text.find("      fingerprint  "), std::string::npos) << text;
    EXPECT_NE(text.find("      influences"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S08_JsonOutputForTools) {
    auto [code, text] = cli({"--json", "lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_TRUE(text.starts_with("{\"task\":\"lib\"")) << text;
    EXPECT_NE(text.find("\"name\":\"backend\",\"type\":\"string\",\"doc\":\"\",\"allowed\":[\"epoll\",\"uring\"]"), std::string::npos) << text;
    EXPECT_NE(text.find("\"instance\":{\"name\":\"lib:debug=false:backend=epoll@linux-amd64-gcc\""), std::string::npos) << text;
    // Everything the debug level shows, without -vv.
    for (const char* s : {"\"inputs\":[", "\"command\":[", "\"influences\":{"}) EXPECT_NE(text.find(s), std::string::npos) << s << "\n" << text;
}

TEST_F(InspectTest, ENGINE009_S09_InspectingChangesNothing) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    ASSERT_EQ(build("lib:backend=epoll").exit_code, 0);
    auto snapshot = [&] {
        std::map<std::string, std::string> out;
        for (const fs::path& root : {ws / ".jolt", cache}) {
            for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
                if (!it->is_regular_file()) continue;
                std::ifstream f(it->path(), std::ios::binary);
                std::stringstream ss;
                ss << f.rdbuf();
                out[it->path().string()] = ss.str() + "@" + std::to_string(fs::last_write_time(it->path()).time_since_epoch().count());
            }
        }
        return out;
    };
    auto before = snapshot();
    // Files the build hashed within 2 s of their last change aren't kept in
    // the digest index (DIST-001); now older, inspecting hashes them again
    // and would keep them, which mustn't change the cache's directory.
    for (const char* f : {"lib/a.cpp", "lib/x.h", "zlib/z.cpp"}) fs::last_write_time(ws / f, fs::last_write_time(ws / f) - std::chrono::hours(1));
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto after = snapshot();
    // The toolchain identity cache may be written; nothing else changes.
    std::erase_if(before, [](const auto& kv) { return kv.first.find("/toolchains/") != std::string::npos; });
    std::erase_if(after, [](const auto& kv) { return kv.first.find("/toolchains/") != std::string::npos; });
    EXPECT_EQ(before, after);
}

TEST_F(InspectTest, ENGINE009_AnUnknownTaskIsReportedAsJoltBuildReportsIt) {
    auto r = inspect("nosuch");
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("there is no task named \"nosuch\""), std::string::npos) << errors(r);
}

TEST_F(InspectTest, ENGINE009_S10_TheDefaultLevelShowsNoJobsAndFingerprintsNothing) {
    // A toolchain that isn't installed: discovering it would fail.
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os                = "linux"
  arch              = "amd64"
  toolchain         = "gcc"
  toolchain.version = "99"
}
)");
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(r.inspection->has_instance);
    EXPECT_TRUE(r.inspection->jobs.empty());
    auto [code, text] = cli({"lib:backend=epoll"});
    EXPECT_EQ(code, 0) << text;
    for (const char* s : {"Parameters", "Dependencies", "Rules", "Artifacts"}) EXPECT_NE(text.find(s), std::string::npos) << s << "\n" << text;
    for (const char* s : {"Jobs", "fingerprint", "command", "g++-99"}) EXPECT_EQ(text.find(s), std::string::npos) << s << "\n" << text;
    // The debug level does discover it, and says why it can't.
    auto d = inspect("lib:backend=epoll", InspectLevel::debug);
    ASSERT_FALSE(d.inspection->jobs.empty());
    EXPECT_NE(d.inspection->jobs[0].waits_for.at(0).find("g++-99"), std::string::npos);
}

TEST_F(InspectTest, ENGINE009_S11_TheVerboseLevelShowsEachJobsKindAndNameOnly) {
    auto r = inspect("lib:backend=epoll", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_EQ(r.inspection->jobs.size(), 2u);
    EXPECT_EQ(r.inspection->jobs[0].kind, "cxx.compile");
    EXPECT_EQ(r.inspection->jobs[0].name, "lib:debug=false:backend=epoll@linux-amd64-gcc cxx.compile a.cpp.o");
    for (const auto& j : r.inspection->jobs) {
        EXPECT_FALSE(j.fingerprint) << j.name;
        EXPECT_TRUE(j.inputs.empty() && j.outputs.empty() && j.command.empty()) << j.name;
    }
    auto [code, text] = cli({"-v", "lib:backend=epoll"});
    EXPECT_EQ(code, 0) << text;
    EXPECT_NE(text.find("lib:debug=false:backend=epoll@linux-amd64-gcc cxx.compile a.cpp.o"), std::string::npos) << text;
    EXPECT_NE(text.find("cxx.archive"), std::string::npos) << text;
    for (const char* s : {"fingerprint", "inputs", "outputs", "command"}) EXPECT_EQ(text.find(s), std::string::npos) << s << "\n" << text;
}

TEST_F(InspectTest, ENGINE009_InfluenceIsNoLongerAnOption) {
    for (const char* flag : {"-i", "--influence"}) {
        auto [code, text] = cli({flag, "lib:backend=epoll"});
        EXPECT_NE(code, 0) << flag << "\n" << text;
        EXPECT_NE(text.find(flag[1] == '-' ? "influence" : "i"), std::string::npos) << text;
    }
}
