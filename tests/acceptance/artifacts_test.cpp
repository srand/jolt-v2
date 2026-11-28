// End-to-end tests of named artifacts and deps (DSL-009).
#include "engine/cpus.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

// A library rule that exports headers and an archive, as rule.cxx.library
// will (CXX-002), and an executable rule whose job shows what it read.
const char* rules = R"(host sh
host jolttest

rule library {
  param headers: list<path> = []
  param incpaths: list<path> = []
  use host.sh
  use host.jolttest
  job {
    inputs  = headers
    outputs = ["include.stamp"]
    run     = ["${host.sh}", "-c", "echo headers > ${out}/include.stamp"]
  }
  job {
    outputs = ["lib.a"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", "1", "${out}/lib.a", "archive"]
  }
  export headers {
    incpaths = incpaths
    files    = outputs(".stamp")
  }
  export archive { files = outputs(".a") }
}

rule executable {
  use host.sh
  job {
    inputs  = deps.headers.files
    outputs = ["main.o"]
    run     = ["${host.sh}", "-c", "echo compiled > ${out}/main.o"] + deps.headers.incpaths
  }
  job {
    inputs  = outputs(".o") + deps.archive.files
    outputs = ["app"]
    run     = ["${host.sh}", "-c", "echo linked > ${out}/app"]
  }
  export bin { files = outputs("app") }
}
)";

class ArtifactsTest : public ::testing::Test {
protected:
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        jolt::testing::HelperOnPath();  // host jolttest
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("artifacts-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("build/rules/test.rules", rules);
        write("lib/include/lib.h", "");
        write("lib/jolt.build", "task lib {\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
        write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.executable\n}\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    SessionResult run(std::vector<std::string> requests, bool jobs = false) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The run arguments of the instance's first job.
    static std::string firstJobArgs(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name != instance || i.jobs.empty()) continue;
            std::string s;
            for (const auto& a : i.jobs[0].run) s += a.String() + " ";
            return s;
        }
        return "(no such instance)";
    }
};

}  // namespace

TEST_F(ArtifactsTest, DSL009_S01_ConsumerSeesADependencysExportedFields) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(firstJobArgs(r, "app@linux-amd64-gcc").find("path:lib/include"), std::string::npos) << firstJobArgs(r, "app@linux-amd64-gcc");
}

TEST_F(ArtifactsTest, DSL009_S03_HeadersAreTransitive) {
    write("base/include/base.h", "");
    write("base/jolt.build", "task base {\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("lib/jolt.build", "task lib {\n  requires = [base]\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string args = firstJobArgs(r, "app@linux-amd64-gcc");
    EXPECT_NE(args.find("path:base/include"), std::string::npos) << args;
    EXPECT_NE(args.find("path:lib/include"), std::string::npos) << args;
}

TEST_F(ArtifactsTest, DSL009_S04_PrivateDependencyIsNotPassedUp) {
    write("zlib/include/zlib.h", "");
    write("zlib/jolt.build", "task zlib {\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("lib/jolt.build", "task lib {\n  requires = [private zlib]\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string args = firstJobArgs(r, "app@linux-amd64-gcc");
    EXPECT_EQ(args.find("zlib"), std::string::npos) << args;
    EXPECT_NE(args.find("path:lib/include"), std::string::npos) << args;
}

TEST_F(ArtifactsTest, DSL009_S02_CompilesWaitForHeadersNotForTheArchive) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    // The compile runs while the archive job sleeps, on a CPU of its own.
    if (jolt::engine::LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    auto r = run({"app"}, /*jobs=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* compile = nullptr;
    const JobInfo* archive = nullptr;
    for (const auto& j : r.jobs) {
        if (j.name == "app@linux-amd64-gcc job main.o") compile = &j;
        if (j.name == "lib@linux-amd64-gcc job lib.a") archive = &j;
    }
    ASSERT_TRUE(compile && archive) << printed;
    EXPECT_LT(compile->started, archive->finished) << "O3: the compile doesn't wait for the archive";
}
