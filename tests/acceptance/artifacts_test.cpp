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

namespace {

// A rule whose job reads one directory, as rule.cmake reads srcdir.
const char* treeRule = R"(rule tree {
  param srcdir: path = "."
  use host.sh
  job {
    inputs  = [srcdir]
    outputs = ["done"]
    run     = ["${host.sh}", "-c", "true"]
  }
}
)";

const char* sha = "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460";

// The first input of the instance's first job.
const jolt::dsl::Value* firstInput(const SessionResult& r, const std::string& instance) {
    for (const auto& i : r.instances) {
        if (i.name == instance && !i.jobs.empty() && !i.jobs[0].inputs.empty()) return &i.jobs[0].inputs[0];
    }
    return nullptr;
}

}  // namespace

TEST_F(ArtifactsTest, DSL009_S07_ATaskReadsOneDependencysArtifactByTheDependencysName) {
    write("build/rules/tree.rules", treeRule);
    write("third_party/jolt.build", std::string("task protobuf_src {\n  use rule.http.get\n  http.url    = \"https://files.example/p.tar.gz\"\n  http.sha256 = \"") + sha +
                                        "\"\n}\n\ntask abseil_src {\n  use rule.http.get\n  http.url    = \"https://files.example/a.tar.gz\"\n  http.sha256 = \"" + sha +
                                        "\"\n}\n");
    write("protobuf/jolt.build", "task protobuf {\n  use rule.tree\n  requires    = [protobuf_src, abseil_src]\n  tree.srcdir = protobuf_src.download.dir\n}\n");
    auto r = run({"protobuf"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* in = firstInput(r, "protobuf@linux-amd64-gcc");
    ASSERT_TRUE(in);
    EXPECT_EQ(in->kind, jolt::dsl::Value::Kind::path);
    EXPECT_EQ(in->text, "tree/");
    EXPECT_TRUE(in->producer.starts_with("protobuf_src@")) << in->producer;
}

TEST_F(ArtifactsTest, DSL009_S08_ADottedDependencyNameIsResolvedByTheLongestMatch) {
    write("build/rules/tree.rules", treeRule);
    write("jroot/inc/a.h", "");
    write("jlib/inc/b.h", "");
    write("jroot/jolt.build", "task jolt {\n  use rule.library\n  export headers { incpaths = [\"inc\"] }\n}\n");
    write("jlib/jolt.build", "task jolt.lib {\n  use rule.library\n  export headers { incpaths = [\"inc\"] }\n}\n");
    write("app2/jolt.build", "task app2 {\n  use rule.tree\n  requires    = [jolt, jolt.lib]\n  tree.srcdir = jolt.lib.headers.incpaths[0]\n}\n");
    auto r = run({"app2"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* in = firstInput(r, "app2@linux-amd64-gcc");
    ASSERT_TRUE(in);
    EXPECT_EQ(in->text, "jlib/inc");
}

TEST_F(ArtifactsTest, DSL009_S09_ReadingATaskThatIsntADirectDependencyIsAnError) {
    write("build/rules/tree.rules", treeRule);
    write("base/jolt.build", "task base {\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.tree\n  requires    = [lib]\n  tree.srcdir = base.headers.incpaths[0]\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"base\""), std::string::npos) << e;
    EXPECT_NE(e.find("isn't in the requires of \"app\""), std::string::npos) << e;
    EXPECT_NE(e.find("app/jolt.build:4:"), std::string::npos) << e;
}

TEST_F(ArtifactsTest, DSL009_S10_ADependencyWithoutTheArtifactReadIsAnError) {
    write("build/rules/tree.rules", treeRule);
    write("app/jolt.build", "task app {\n  use rule.tree\n  requires    = [lib]\n  tree.srcdir = lib.download.dir\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"\"lib\"", "\"download\"", "\"archive\"", "\"headers\"", "app/jolt.build:4:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// The scenario's param srcdir of rule.cmake is cmake.srcdir since DSL-008
// prefixed the params of the builtin rules.
TEST_F(ArtifactsTest, DSL009_S11_ADependencyNamedLikeAParamOfTheTasksRulesIsAnError) {
    write("srcdir/jolt.build", "task cmake.srcdir {\n  use rule.library\n}\n");
    write("zlib/jolt.build", "task zlib {\n  use rule.cmake\n  requires = [cmake.srcdir]\n}\n");
    auto r = run({"zlib"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"dependency \"cmake.srcdir\"", "param \"cmake.srcdir\" of rule.cmake", "zlib/jolt.build:3:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

namespace {

// A generator that provides the directory of what it generates (DSL-008).
const char* genProtoRule = R"(rule gen.proto {
  param protos: list<path>
  use host.sh
  job {
    inputs  = protos
    outputs = ["gen/"]
    run     = ["${host.sh}", "-c", "mkdir ${out}/gen"]
  }
  provides incpaths += outputs("gen/")
}
)";

}  // namespace

TEST_F(ArtifactsTest, DSL009_S12_AnExportBlockReadsAResult) {
    write("build/rules/gen.rules", genProtoRule);
    write("proto/a.proto", "");
    write("proto/jolt.build", "task proto {\n  p = use rule.gen.proto { protos = [\"a.proto\"] }\n  use rule.library\n  export headers { incpaths += p.incpaths }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.executable\n  requires = [proto]\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = firstJobArgs(r, "app@linux-amd64-gcc");
    // The generated directory, by its path in its job's output directory;
    // proto's own directory would be proto/gen/.
    EXPECT_NE(a.find("\"${path:gen/}\""), std::string::npos) << a;
    // Produced by the rule.gen.proto job of proto.
    std::vector<std::string> producers;
    for (const auto& i : r.instances) {
        if (i.name != "app@linux-amd64-gcc" || i.jobs.empty()) continue;
        for (const auto& arg : i.jobs[0].run) {
            for (const auto& seg : arg.segments) {
                if (seg.kind == jolt::dsl::Segment::Kind::path && seg.text == "gen/") producers.push_back(seg.producer);
            }
        }
    }
    EXPECT_EQ(producers, (std::vector<std::string>{"proto@linux-amd64-gcc/gen.proto#0"}));
}

TEST_F(ArtifactsTest, DSL009_S13_AnExportBlockReadingAResultOfALaterUseLineIsAnError) {
    write("build/rules/gen.rules", genProtoRule);
    write("proto/a.proto", "");
    write("proto/jolt.build", "task proto {\n  use rule.library\n  p = use rule.gen.proto { protos = [\"a.proto\"] }\n  export headers { incpaths += p.incpaths }\n}\n");
    auto r = run({"proto"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"proto/jolt.build:4:", "result \"p\"", "export block", "proto/jolt.build:3"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// A dependency named like a result of the task is an error naming the
// requires entry's location, and the result's use line (DSL-009 rule 13,
// DSL-008 rule 20).
TEST_F(ArtifactsTest, DSL009_ADependencyNamedLikeAResultNamesTheRequiresEntry) {
    write("build/rules/gen.rules", genProtoRule);
    write("proto/a.proto", "");
    write("p/jolt.build", "task p {\n  use rule.library\n}\n");
    write("app/jolt.build", "task app {\n  p = use rule.gen.proto { protos = [\"a.proto\"] }\n  use rule.executable\n\n  requires = [p]\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"dependency \"p\"", "result \"p\"", "app/jolt.build:5", "app/jolt.build:2"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(ArtifactsTest, DSL009_ATaskRequiredTwiceCantBeReadByName) {
    write("build/rules/tree.rules", treeRule);
    write("two/jolt.build", "task two {\n  param v: bool = false\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.tree\n  requires    = [two { v = true }, two]\n  tree.srcdir = two.headers.incpaths[0]\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("requires \"two\" twice"), std::string::npos) << e;
    EXPECT_NE(e.find("app/jolt.build:3:"), std::string::npos) << e;
}

TEST_F(ArtifactsTest, DSL009_ARuleCantReadADependencyByName) {
    write("build/rules/byname.rules", "rule byname {\n  param x: list<path> = lib.headers.incpaths\n}\n");
    write("app/jolt.build", "task app {\n  use rule.byname\n  requires = [lib]\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("unknown name \"lib.headers.incpaths\""), std::string::npos) << errors(r);
}
