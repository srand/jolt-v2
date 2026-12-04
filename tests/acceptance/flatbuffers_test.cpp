// End-to-end tests of rule.flatbuffers.cxx, rule.flatbuffers.go and
// rule.flatbuffers.rust (FLATBUF-001): flatc generates C++ headers that a
// program includes with the FlatBuffers headers (and gRPC services that
// rule.cxx.library compiles against static gRPC libraries), Go that go
// build reads through -overlay with the Go FlatBuffers runtime from a
// module proxy implemented in the test program, and Rust that a crate
// includes from JOLT_GENERATED_DIR, built with the crate flatbuffers from a
// registry implemented in the test program. nix-shell provides flatc, the
// headers and libraries (through PKG_CONFIG_PATH), the Go runtime's source
// and the crates (shell.nix); without one of them, the tests that need it
// skip with a message naming it.
#include "engine/session.hpp"
#include "golang/modules.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <map>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// An argument as text: its text, ${placeholder} and path segments.
std::string plain(const jolt::dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

// Whether a pkg-config module's .pc file is in a directory of PKG_CONFIG_PATH.
bool pkgconfigModule(const std::string& module) {
    std::string p(gopp::os::Getenv("PKG_CONFIG_PATH").view());
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t c = p.find(':', k);
        std::string dir = p.substr(k, c == std::string::npos ? std::string::npos : c - k);
        if (!dir.empty() && Exists(Join(dir, module + ".pc"))) return true;
        if (c == std::string::npos) break;
        k = c + 1;
    }
    return false;
}

std::string errors(const SessionResult& r) {
    std::string s;
    for (const auto& e : r.errors) s += e + "\n";
    return s;
}

// The jobs of a kind that the task instances declare.
std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& kind) {
    std::vector<const jolt::dsl::DeclaredJob*> out;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
    }
    return out;
}

std::string command(const jolt::dsl::DeclaredJob& j) {
    std::string s;
    for (const auto& a : j.run) s += plain(a) + "\n";
    return s;
}

const JobInfo* ranJob(const SessionResult& r, const std::string& part) {
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.name.find(part) != std::string::npos) return &j;
    }
    return nullptr;
}

bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

bool endsWithAny(const std::vector<std::string>& v, const std::string& suffix) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& s) { return s.ends_with(suffix); });
}

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// The FlatBuffers headers, gRPC and the protobuf headers that gRPC's
// headers include, described by pkg-config modules
// (PKGCONFIG-002); and a rule that copies a program, for a task whose bin
// artifact's program is a copy of flatc.
const char* rulesText = R"(syslib flatbuffers { pkgconfig = "flatbuffers" }

syslib protobuf { pkgconfig = "protobuf" }

syslib grpc { pkgconfig = "grpc++" }

host jtcopy

rule copied {
  param program: path
  param name: string
  use host.jtcopy
  job {
    inputs  = [program]
    outputs = ["bin/${name}"]
    run     = ["${host.jtcopy}", "__jolt-test", "copy", program, "${out}/bin/${name}"]
  }
  export bin {
    program = outputs("bin/${name}")
  }
}
)";

// FLATBUF-001's Background, with the FlatBuffers headers the task declares
// itself (rule 5).
std::string msgBuild(const std::string& use = "{ schemas = [\"monster.fbs\"] }", const std::string& requires_ = "[syslib.flatbuffers]") {
    return std::format("task msg {{\n  fb = use rule.flatbuffers.cxx {}\n  use rule.cxx.library {{ use fb }}\n  requires = {}\n"
                       "  export headers {{ incpaths += fb.incpaths }}\n}}\n",
                       use, requires_);
}

const char* monsterFbs = "namespace msg;\n\ntable Monster { name: string; hp: short = 100; }\n\nroot_type Monster;\n";

// A program that builds a Monster and reads it back.
const char* appMain = R"(#include "monster_generated.h"
#include <cstdio>
int main() {
    flatbuffers::FlatBufferBuilder b;
    auto name = b.CreateString("jolt");
    b.Finish(msg::CreateMonster(b, name, 7));
    auto m = msg::GetMonster(b.GetBufferPointer());
    std::printf("%s %d\n", m->name()->c_str(), m->hp());
}
)";

class FlatbuffersTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed, savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("flatc")) GTEST_SKIP() << "no flatc on PATH: rule.flatbuffers.cxx isn't tested (FLATBUF-001)";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "flatbuffers-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        // jtcopy, the test program, on PATH.
        MkdirAll(Join(base, "bin"));
        Symlink(HelperProgram(), Join(base, "bin/jtcopy"));
        savedPath = gopp::os::Getenv("PATH").view();
        gopp::os::Setenv("PATH", Join(base, "bin") + ":" + savedPath);
        write("jolt.workspace", workspaceText);
        write("build/rules/system.rules", rulesText);
        write("msg/jolt.build", msgBuild());
        write("msg/monster.fbs", monsterFbs);
        write("app/jolt.build", "task app {\n  requires = [msg]\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", appMain);
    }
    void TearDown() override {
        if (!savedPath.empty()) gopp::os::Setenv("PATH", savedPath);
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    // The jobs of a kind that a task instance declares.
    static std::vector<const jolt::dsl::DeclaredJob*> jobsOf(const SessionResult& r, const std::string& instance, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    // The sources of a task instance's compiles.
    static std::vector<std::string> compiled(const SessionResult& r, const std::string& instance) {
        std::vector<std::string> out;
        for (const auto* j : jobsOf(r, instance, "cxx.compile")) out.push_back(jolt::dsl::Value(j->fields.at("source")).text);
        return out;
    }
    std::string program(const std::string& task, const std::string& name) {
        return jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc", task, "bin", name)}).value_or("(failed)");
    }
};

}  // namespace

TEST_F(FlatbuffersTest, FLATBUF001_S01_FlatcGeneratesCxxHeadersThatTasksInclude) {
    if (!pkgconfigModule("flatbuffers")) GTEST_SKIP() << "no pkg-config module flatbuffers on PKG_CONFIG_PATH: the generated header isn't compiled (FLATBUF-001)";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // One flatbuffers.generate job runs flatc --cpp for msg/monster.fbs.
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    const std::string cmd = command(*gen[0]);
    EXPECT_EQ(cmd, "${host.flatc}\n--cpp\n-o\n${out}/cpp\n-I\nmsg\nmsg/monster.fbs\n");
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h"}));
    EXPECT_TRUE(has(gen[0]->hosts, "flatc"));
    // The generated code has no object API unless flags asks for it.
    EXPECT_EQ(cmd.find("--gen-object-api"), std::string::npos);
    // Nothing to compile without gRPC, and app, which requires msg, includes
    // monster_generated.h.
    EXPECT_TRUE(compiled(r, "msg@linux-amd64-gcc").empty());
    EXPECT_EQ(program("app", "app"), "jolt 7\n");
}

// The flags go to flatc, as --gen-object-api (FLATBUF-001 rule 3).
TEST_F(FlatbuffersTest, FLATBUF001_FlagsGoToFlatc) {
    if (!pkgconfigModule("flatbuffers")) GTEST_SKIP() << "no pkg-config module flatbuffers on PKG_CONFIG_PATH: the generated header isn't compiled (FLATBUF-001)";
    write("msg/jolt.build", msgBuild("{\n    schemas = [\"monster.fbs\"]\n    flags   = [\"--gen-object-api\"]\n  }"));
    write("app/main.cpp", R"(#include "monster_generated.h"
#include <cstdio>
int main() {
    msg::MonsterT t;
    t.name = "object";
    flatbuffers::FlatBufferBuilder b;
    b.Finish(msg::Monster::Pack(b, &t));
    std::printf("%s\n", msg::GetMonster(b.GetBufferPointer())->UnPack()->name.c_str());
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_NE(command(*gen[0]).find("\n--gen-object-api\nmsg/monster.fbs\n"), std::string::npos) << command(*gen[0]);
    EXPECT_EQ(program("app", "app"), "object\n");
}

// The schema counts in the job's fingerprint by its contents (FLATBUF-001
// rule 7, IDENT-INV-001): built again, nothing runs; with another field,
// flatc and the program's compile run again.
TEST_F(FlatbuffersTest, FLATBUF001_TheSchemaCountsInTheFingerprint) {
    if (!pkgconfigModule("flatbuffers")) GTEST_SKIP() << "no pkg-config module flatbuffers on PKG_CONFIG_PATH: the generated header isn't compiled (FLATBUF-001)";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranJob(r, "flatbuffers.generate")) << printed;
    write("msg/monster.fbs", "namespace msg;\n\ntable Monster { name: string; hp: short = 100; mana: short = 150; }\n\nroot_type Monster;\n");
    write("app/main.cpp", std::string(appMain).replace(std::string(appMain).find("m->hp()"), 7, "m->mana()"));
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "flatbuffers.generate")) << printed;
    EXPECT_EQ(program("app", "app"), "jolt 150\n");
}

TEST_F(FlatbuffersTest, FLATBUF001_S04_GrpcServicesAreGeneratedWithGrpcTrue) {
    write("msg/jolt.build", msgBuild("{\n    schemas = [\"monster.fbs\"]\n    grpc    = true\n  }", "[syslib.flatbuffers, syslib.grpc, syslib.protobuf]"));
    write("msg/monster.fbs", std::string(monsterFbs) + "\n// rpc_service Commented { Say(Monster): Monster; }\nrpc_service Greeter { Say(Monster): Monster; }\n");
    write("app/main.cpp", R"(#include "monster.grpc.fb.h"
#include <grpcpp/grpcpp.h>
#include <cstdio>
int main() {
    auto channel = grpc::CreateChannel("localhost:1", grpc::InsecureChannelCredentials());
    auto stub = msg::Greeter::NewStub(channel);
    std::printf("%s\n", stub ? "stub" : "none");
}
)");
    const bool compiles = pkgconfigModule("flatbuffers") && pkgconfigModule("grpc++") && pkgconfigModule("protobuf");
    auto r = run({compiles ? "app" : "msg"});
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    // flatc runs with --grpc, and fb.sources holds monster.grpc.fb.cc.
    const std::string cmd = command(*gen[0]);
    EXPECT_TRUE(cmd.starts_with("${host.flatc}\n--cpp\n--grpc\n")) << cmd;
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h", "cpp/monster.grpc.fb.cc", "cpp/monster.grpc.fb.h"}));
    const JobInfo* ran = ranJob(r, "flatbuffers.generate");
    ASSERT_TRUE(ran) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r);
    const std::vector<std::string> sources = compiled(r, "msg@linux-amd64-gcc");
    EXPECT_EQ(sources.size(), 1u);
    EXPECT_TRUE(endsWithAny(sources, "cpp/monster.grpc.fb.cc"));
    if (!compiles) GTEST_SKIP() << "no pkg-config modules flatbuffers, grpc++ and protobuf on PKG_CONFIG_PATH: the generated gRPC code isn't compiled (FLATBUF-001)";
    // The library compiles it against gRPC, and app links a client.
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program("app", "app"), "stub\n");
}

// A schema without an rpc_service has no gRPC files (FLATBUF-001 rule 4):
// flatc writes none for it.
TEST_F(FlatbuffersTest, FLATBUF001_ASchemaWithoutServicesHasNoGrpcFiles) {
    write("msg/jolt.build", msgBuild("{\n    schemas = [\"monster.fbs\"]\n    grpc    = true\n  }", "[]"));
    auto r = run({"msg"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h"}));
}

// With grpc = true, a schema a job of the same task produces is an
// evaluation error naming the schema and the param grpc: its rpc_service
// declarations are read when the task is evaluated (FLATBUF-001 rule 6).
TEST_F(FlatbuffersTest, FLATBUF001_S07_GrpcWithASchemaTheTaskGeneratesIsAnEvaluationError) {
    write("build/rules/gen.rules", R"(rule gen.fbs {
  use host.jtcopy
  job {
    outputs = ["monster.fbs"]
    run     = ["${host.jtcopy}", "__jolt-test", "tree", "${out}", "monster.fbs=namespace msg; table Monster { name: string; hp: short = 100; } root_type Monster;"]
  }
  provides schemas = outputs(".fbs")
}
)");
    write("msg/jolt.build", "task msg {\n  fbs = use rule.gen.fbs\n  fb = use rule.flatbuffers.cxx {\n    schemas = fbs.schemas\n    grpc    = true\n  }\n"
                            "  use rule.cxx.library { use fb }\n}\n");
    auto r = run({"msg"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"msg/jolt.build:", "the task \"msg\"", "grpc (flatbuffers.grpc) = true", "the schema \"monster.fbs\""}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(ranJob(r, "msg@")) << printed;
    // Without grpc, the generated schema is compiled, with the default
    // include_paths, the dir of each of schemas: the top of the generating
    // job's output, still produced by that job (DSL-002 rule 6).
    write("msg/jolt.build", "task msg {\n  fbs = use rule.gen.fbs\n  fb = use rule.flatbuffers.cxx { schemas = fbs.schemas }\n  export headers { incpaths += fb.incpaths }\n}\n");
    r = run({"msg"});
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto copy = jobsOf(r, "msg@linux-amd64-gcc", "job");
    ASSERT_EQ(copy.size(), 1u);
    std::vector<std::pair<std::string, std::string>> includes;  // producer, path
    for (std::size_t k = 0; k + 1 < gen[0]->run.size(); ++k) {
        if (plain(gen[0]->run[k]) != "-I") continue;
        for (const auto& seg : gen[0]->run[k + 1].segments) {
            if (seg.kind == jolt::dsl::Segment::Kind::path) includes.emplace_back(seg.producer, seg.text);
        }
    }
    EXPECT_EQ(includes, (std::vector<std::pair<std::string, std::string>>{{copy[0]->id, ""}})) << command(*gen[0]);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h"}));
    EXPECT_TRUE(ranJob(r, "flatbuffers.generate")) << printed;
}

// A generated schema that includes another one beside it compiles with the
// default include_paths, the directory that holds them in the generating
// job's output (DSL-002 rule 6, FLATBUF-001 rule 2).
TEST_F(FlatbuffersTest, FLATBUF001_AGeneratedSchemaIncludesOneBesideItWithTheDefaultIncludePaths) {
    write("build/rules/gen.rules", R"(rule gen.fbs {
  use host.jtcopy
  job {
    outputs = ["fbs/vec.fbs", "fbs/monster.fbs"]
    run     = ["${host.jtcopy}", "__jolt-test", "tree", "${out}", "fbs/vec.fbs=namespace common; struct Vec3 { x: float; y: float; z: float; }", "fbs/monster.fbs=include 'vec.fbs'; namespace msg; table Monster { name: string; pos: common.Vec3; } root_type Monster;"]
  }
  provides schemas = outputs(".fbs")
}
)");
    write("msg/jolt.build", "task msg {\n  fbs = use rule.gen.fbs\n  fb = use rule.flatbuffers.cxx { schemas = fbs.schemas }\n  export headers { incpaths += fb.incpaths }\n}\n");
    auto r = run({"msg"});
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << command(*gen[0]);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/vec_generated.h", "cpp/monster_generated.h"}));
    EXPECT_TRUE(ranJob(r, "flatbuffers.generate")) << printed;
}

// With grpc = true, a schema a job of a dependency produces is an
// evaluation error too (FLATBUF-001 rule 6).
TEST_F(FlatbuffersTest, FLATBUF001_S13_GrpcWithASchemaADependencyGeneratesIsAnEvaluationError) {
    write("build/rules/gen.rules", R"(rule gen.fbs {
  use host.jtcopy
  job {
    outputs = ["monster.fbs"]
    run     = ["${host.jtcopy}", "__jolt-test", "tree", "${out}", "monster.fbs=namespace msg; table Monster { name: string; hp: short = 100; } root_type Monster;"]
  }
  provides schemas = outputs(".fbs")
}
)");
    write("gen/jolt.build", "task fbsgen {\n  fbs = use rule.gen.fbs\n  export schemas { files = fbs.schemas }\n}\n");
    write("msg/jolt.build", "task msg {\n  requires = [fbsgen]\n  fb = use rule.flatbuffers.cxx {\n    schemas = fbsgen.schemas.files\n    grpc    = true\n  }\n"
                            "  use rule.cxx.library { use fb }\n}\n");
    auto r = run({"msg"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"msg/jolt.build:", "the task \"msg\"", "grpc (flatbuffers.grpc) = true", "the schema \"monster.fbs\"", "a file a job produces"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(ranJob(r, "flatbuffers.generate")) << printed;
    // Without grpc, it is compiled as any other, with the default
    // include_paths: the top of fbsgen's job's output (DSL-002 rule 6).
    write("msg/jolt.build", "task msg {\n  requires = [fbsgen]\n  fb = use rule.flatbuffers.cxx { schemas = fbsgen.schemas.files }\n  export headers { incpaths += fb.incpaths }\n}\n");
    r = run({"msg"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "flatbuffers.generate")) << printed;
}

// rule.flatbuffers.go's module names the root of a Go module and takes
// workspace paths only, as rule.protobuf.go's: a directory a job of the
// task produces is an evaluation error naming the rule, the param and the
// location (FLATBUF-001 rule 2, DSL-008 rule 36).
TEST_F(FlatbuffersTest, FLATBUF001_APathAJobProducesIsAnErrorForModule) {
    const std::string http = "use rule.http.get {\n    url    = \"https://files.example/svc.tar.gz\"\n    sha256 = \"" + std::string(64, 'a') + "\"\n  }\n";
    write("svc/msg/monster.fbs", monsterFbs);
    write("svc/jolt.build", "task svc {\n  src = " + http + "  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    module  = src.dir\n"
                            "    package = \"msg\"\n  }\n}\n");
    auto r = run({"svc"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"rule.flatbuffers.go", "\"module\" (go.module)", "svc/jolt.build:8:", "workspace paths only"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(FlatbuffersTest, FLATBUF001_S05_ASchemaThatDoesntCompileFailsTheJob) {
    write("msg/monster.fbs", "namespace msg;\n\ntable Monster { name: string hp: short; }\n");
    auto r = run({"msg"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    for (const char* s : {"flatbuffers.generate", "flatc exited with code 1", "msg/monster.fbs:3:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    // By its workspace path, not where the job read it.
    EXPECT_EQ(e.find(Join(ws, "msg/monster.fbs")), std::string::npos) << e;
}

TEST_F(FlatbuffersTest, FLATBUF001_EmptySchemasIsAnErrorNamingTheTask) {
    write("msg/jolt.build", "task msg {\n  fb = use rule.flatbuffers.cxx { schemas = [] }\n  use rule.cxx.library { use fb }\n}\n");
    auto r = run({"msg"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"msg/jolt.build:2:", "the task \"msg\"", "schemas"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(FlatbuffersTest, FLATBUF001_S06_IncludesFromADependencysSchemas) {
    if (!pkgconfigModule("flatbuffers")) GTEST_SKIP() << "no pkg-config module flatbuffers on PKG_CONFIG_PATH: the generated header isn't compiled (FLATBUF-001)";
    // fbs/ is the include path of common's schemas, as fbs/common/vec.fbs
    // is included as common/vec.fbs.
    write("fbs/jolt.build", R"(task common {
  fb = use rule.flatbuffers.cxx {
    schemas       = ["common/vec.fbs"]
    include_paths = ["."]
  }
  use rule.cxx.library { use fb }
  requires = [syslib.flatbuffers]
  export headers { incpaths += fb.incpaths }
}
)");
    write("fbs/common/vec.fbs", "namespace common;\n\nstruct Vec3 { x: float; y: float; z: float; }\n");
    write("msg/monster.fbs", "include \"common/vec.fbs\";\n\nnamespace msg;\n\ntable Monster { name: string; hp: short = 100; pos: common.Vec3; }\n\n"
                             "root_type Monster;\n");
    write("msg/jolt.build", msgBuild("{ schemas = [\"monster.fbs\"] }", "[syslib.flatbuffers, common]"));
    write("app/main.cpp", R"(#include "monster_generated.h"
#include <cstdio>
int main() {
    flatbuffers::FlatBufferBuilder b;
    auto name = b.CreateString("jolt");
    common::Vec3 pos(1, 2, 3);
    b.Finish(msg::CreateMonster(b, name, 7, &pos));
    auto m = msg::GetMonster(b.GetBufferPointer());
    std::printf("%s %g\n", m->name()->c_str(), m->pos()->z());
}
)");
    auto r = run({"app"});
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << command(*gen[0]);
    // flatc runs with -I for the schemas of common, and generates only
    // monster_generated.h.
    const std::string cmd = command(*gen[0]);
    EXPECT_NE(cmd.find("-I\nmsg\n-I\nfbs\n"), std::string::npos) << cmd;
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h"}));
    bool readsCommon = false;
    for (const auto& in : gen[0]->inputs) readsCommon |= in.text == "fbs/common/vec.fbs";
    EXPECT_TRUE(readsCommon);
    EXPECT_EQ(program("app", "app"), "jolt 3\n");
}

// The flatbuffers artifact is transitive, except through a private
// dependency, like headers (FLATBUF-001 rule 3, DSL-009 rule 7).
TEST_F(FlatbuffersTest, FLATBUF001_S15_IncludesThroughADependencysDependency) {
    auto task = [&](const std::string& name, const std::string& requires_) {
        write(name + "/jolt.build", std::format("task {} {{\n  fb = use rule.flatbuffers.cxx {{ schemas = [\"{}.fbs\"] }}\n  use rule.cxx.library {{ use fb }}\n"
                                                "  requires = [{}]\n  export headers {{ incpaths += fb.incpaths }}\n}}\n",
                                                name, name, requires_));
    };
    task("a", "b");
    task("b", "c");
    task("c", "");
    write("a/a.fbs", "include \"b.fbs\";\n\nnamespace a;\n\ntable A { b: b.B; }\n");
    write("b/b.fbs", "include \"c.fbs\";\n\nnamespace b;\n\ntable B { c: c.C; }\n");
    write("c/c.fbs", "namespace c;\n\ntable C { value: long; }\n");
    auto r = run({"a"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobsOf(r, "a@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    // flatc runs with -I for the schemas of b and of c, and generates only
    // a_generated.h.
    const std::string cmd = command(*gen[0]);
    for (const char* s : {"-I\na\n", "-I\nb\n", "-I\nc\n"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/a_generated.h"}));
    bool readsC = false;
    for (const auto& in : gen[0]->inputs) readsC |= in.text == "c/c.fbs";
    EXPECT_TRUE(readsC);
    bool ran = false;
    for (const auto& j : r.jobs) ran |= j.kind == "job" && j.name.starts_with("a@") && j.name.find("flatbuffers.generate") != std::string::npos;
    EXPECT_TRUE(ran) << printed;

    // Through a private dependency, c's flatbuffers artifact isn't passed
    // on: a doesn't see it, and b.fbs's include of c.fbs isn't found.
    task("b", "private c");
    r = run({"a"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    gen = jobsOf(r, "a@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    EXPECT_EQ(command(*gen[0]).find("-I\nc\n"), std::string::npos) << command(*gen[0]);
    EXPECT_NE(errors(r).find("c.fbs"), std::string::npos) << errors(r);
}

// flatc from a task instead of the machine (FLATBUF-001 rule 2, DSL-008):
// the job runs the staged program of the task's bin artifact, after the job
// that produces it.
TEST_F(FlatbuffersTest, FLATBUF001_FlatcFromATaskInsteadOfTheMachine) {
    auto flatc = OnPath("flatc");
    ASSERT_TRUE(flatc);
    MkdirAll(Join(ws, "tools"));
    ASSERT_TRUE(CopyFile(Canonical(*flatc), Join(ws, "tools", "flatc.real")));
    write("tools/jolt.build", "task flatc.tools {\n  use rule.copied {\n    program = \"flatc.real\"\n    name    = \"flatc\"\n  }\n}\n");
    write("msg/jolt.build", "task msg {\n  fb = use rule.flatbuffers.cxx { schemas = [\"monster.fbs\"] }\n  use rule.cxx.library { use fb }\n"
                            "  flatbuffers.flatc = task flatc.tools@exec\n}\n");
    auto r = run({"msg"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobsOf(r, "msg@linux-amd64-gcc", "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_TRUE(command(*gen[0]).starts_with("${tool:flatc}\n")) << command(*gen[0]);
    EXPECT_FALSE(has(gen[0]->hosts, "flatc"));
    EXPECT_TRUE(has(gen[0]->tools, "flatc"));
    const JobInfo* copy = ranJob(r, "flatc.tools@");
    const JobInfo* generate = ranJob(r, "flatbuffers.generate");
    ASSERT_TRUE(copy && generate) << printed;
    EXPECT_GT(generate->started, copy->finished);
}

// ---- Go

namespace {

// The module zip of the Go FlatBuffers runtime, as the module proxy
// protocol serves it: the package go/ of the FlatBuffers source and its
// LICENSE below <path>@<version>/; and its files, by name, for its h1:
// hash. (The test's proxy serves what its go.sum hashes.)
std::string flatbuffersZip(const std::string& src, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& files) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto w = gopp::make_ptr<gopp::zip::Writer>(buf);
    std::vector<std::string> names = {"LICENSE"};
    for (const auto& e : ReadDirNames(Join(src, "go"))) {
        if (e.ends_with(".go")) names.push_back("go/" + e);
    }
    for (const auto& e : names) {
        auto [fw, err] = w->Create(prefix + e);
        EXPECT_FALSE(err);
        files.emplace_back(prefix + e, ReadFile(Join(src, e)));
        EXPECT_FALSE(gopp::io::WriteString(*fw, files.back().second).second);
    }
    EXPECT_FALSE(w->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

class FlatbuffersGoTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::map<std::string, std::string> served;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("flatc")) GTEST_SKIP() << "no flatc on PATH: rule.flatbuffers.go isn't tested (FLATBUF-001)";
        auto v = jolt::ident::Output({"go", "env", "GOVERSION"});
        if (!v || !v->starts_with("go")) GTEST_SKIP() << "no go on PATH: rule.flatbuffers.go isn't tested (FLATBUF-001)";
        const std::string src(gopp::os::Getenv("JOLT_TEST_GO_FLATBUFFERS").view());
        const std::string version(gopp::os::Getenv("JOLT_TEST_GO_FLATBUFFERS_VERSION").view());
        if (src.empty() || version.empty() || !Exists(Join(src, "go/builder.go"))) {
            GTEST_SKIP() << "no JOLT_TEST_GO_FLATBUFFERS, the source of github.com/google/flatbuffers (shell.nix): rule.flatbuffers.go isn't tested "
                            "(FLATBUF-001)";
        }
        std::string ver = v->substr(2, v->find_first_of(" \n") - 2);
        const std::string minor = ver.substr(0, ver.find('.', ver.find('.') + 1));
        // The module proxy, which serves the Go FlatBuffers runtime: a
        // module without go.mod, whose go.mod is the module line alone.
        std::vector<std::pair<std::string, std::string>> files;
        const std::string zip = flatbuffersZip(src, "github.com/google/flatbuffers@" + version + "/", files);
        const std::string mod = "module github.com/google/flatbuffers\n";
        served["/github.com/google/flatbuffers/@v/" + version + ".zip"] = zip;
        served["/github.com/google/flatbuffers/@v/" + version + ".mod"] = mod;
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
                if (auto it = served.find(r.URL.Path.str()); it != served.end()) {
                    body = it->second;
                    found = true;
                }
            }
            if (!found) {
                w.WriteHeader(404);
                gopp::io::WriteString(w, "not found");
                return;
            }
            gopp::io::WriteString(w, body);
        }));
        auto zipHash = jolt::golang::Hash1(std::move(files));
        ASSERT_EQ(zipHash.index(), 0u) << std::get<1>(zipHash);
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "flatbuffersgo-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"go1\"]\n}\n");
        write("rules/toolchains.rules", "toolchain go1 : go { version = \"" + minor + "\" }\n");
        // FLATBUF-001-S02's task svc.
        write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"msg\"\n  }\n"
                                "  use rule.go.executable { sources = fb.sources }\n}\n");
        write("svc/go.mod", "module example.com/svc\n\ngo 1.23\n\nrequire github.com/google/flatbuffers " + version + "\n");
        write("svc/go.sum", std::format("github.com/google/flatbuffers {} {}\ngithub.com/google/flatbuffers {}/go.mod {}\n", version, std::get<0>(zipHash),
                                        version, jolt::golang::HashMod(mod)));
        write("svc/msg/monster.fbs", monsterFbs);
        write("svc/main.go", R"(package main

import (
	"fmt"

	"example.com/svc/msg"
	flatbuffers "github.com/google/flatbuffers/go"
)

func main() {
	b := flatbuffers.NewBuilder(0)
	name := b.CreateString("jolt")
	msg.MonsterStart(b)
	msg.MonsterAddName(b, name)
	msg.MonsterAddHp(b, 7)
	b.Finish(msg.MonsterEnd(b))
	m := msg.GetRootAsMonster(b.FinishedBytes(), 0)
	fmt.Println(string(m.Name()), m.Hp())
}
)");
    }
    void TearDown() override {
        if (server) server->Close();
        if (base.empty()) return;
        MakeTreeWritable(base);  // go makes its module cache read-only
        RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.goproxy = server->URL.str() + "/";
        return RunSession(o);
    }
};

}  // namespace

TEST_F(FlatbuffersGoTest, FLATBUF001_S02_GeneratedGoBecomesPartOfAGoPackage) {
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // flatc runs with --go, one file per schema in the package msg.
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(command(*gen[0]), "${host.flatc}\n--go\n--gen-onefile\n--go-namespace\nmsg\n-o\n${out}/msg\n-I\nsvc/msg\nsvc/msg/monster.fbs\n");
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"msg/monster_generated.go"}));
    // The go.build job builds with the generated .go file added to msg
    // through -overlay.
    auto build = jobs(r, "go.build");
    ASSERT_EQ(build.size(), 1u);
    EXPECT_NE(command(*build[0]).find("--overlay=msg/monster_generated.go="), std::string::npos) << command(*build[0]);
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/svc/bin/svc")}).value_or("(failed)"), "jolt 7\n");
}

// With grpc, a file per rpc_service, <service>_grpc.go, in the same
// package; the module's go.mod doesn't require google.golang.org/grpc, so
// the generated code doesn't build, with go build's error (FLATBUF-001
// rules 3, 4, 5).
TEST_F(FlatbuffersGoTest, FLATBUF001_GrpcServicesForGo) {
    write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"msg\"\n    grpc    = true\n  }\n"
                            "  use rule.go.executable { sources = fb.sources }\n}\n");
    write("svc/msg/monster.fbs", std::string(monsterFbs) + "rpc_service Greeter { Say(Monster): Monster; }\n");
    auto r = run({"svc"});
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    EXPECT_TRUE(command(*gen[0]).starts_with("${host.flatc}\n--go\n--grpc\n")) << command(*gen[0]);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"msg/monster_generated.go", "msg/Greeter_grpc.go"}));
    const JobInfo* ran = ranJob(r, "flatbuffers.generate");
    ASSERT_TRUE(ran) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r);
    auto build = jobs(r, "go.build");
    ASSERT_EQ(build.size(), 1u);
    EXPECT_NE(command(*build[0]).find("--overlay=msg/Greeter_grpc.go="), std::string::npos);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE((errors(r) + printed).find("google.golang.org/grpc"), std::string::npos) << errors(r) << printed;
}

// Go code is one file per schema, in the package named after the last
// element of package (FLATBUF-001 rule 8).
TEST_F(FlatbuffersGoTest, FLATBUF001_S08_GoCodeIsOneFilePerSchemaInThePackageNamedAfterPackage) {
    write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"internal/msg\"\n  }\n"
                            "  use rule.go.executable { sources = fb.sources }\n}\n");
    std::string main = ReadFile(Join(ws, "svc/main.go"));
    const std::string old = "\"example.com/svc/msg\"";
    main.replace(main.find(old), old.size(), "\"example.com/svc/internal/msg\"");
    write("svc/main.go", main);
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(command(*gen[0]), "${host.flatc}\n--go\n--gen-onefile\n--go-namespace\nmsg\n-o\n${out}/internal/msg\n-I\nsvc/msg\nsvc/msg/monster.fbs\n");
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"internal/msg/monster_generated.go"}));
    auto build = jobs(r, "go.build");
    ASSERT_EQ(build.size(), 1u);
    EXPECT_NE(command(*build[0]).find("--overlay=internal/msg/monster_generated.go="), std::string::npos) << command(*build[0]);
    // The program imports example.com/svc/internal/msg and calls it as the
    // package msg (msg.MonsterStart), which only builds if the generated
    // file is in the package msg.
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/svc/bin/svc")}).value_or("(failed)"), "jolt 7\n");
}

// With grpc = true, a schema whose namespace's last element isn't the Go
// package's name is an evaluation error naming the schema, the namespace
// and the package (FLATBUF-001 rule 8).
TEST_F(FlatbuffersGoTest, FLATBUF001_S09_AGrpcSchemaWhoseNamespaceDoesntMatchTheGoPackageIsAnEvaluationError) {
    write("svc/msg/monster.fbs", "namespace game.data;\n\ntable Monster { name: string; hp: short = 100; }\n\nroot_type Monster;\n\n"
                                 "rpc_service Greeter { Say(Monster): Monster; }\n");
    write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"msg\"\n    grpc    = true\n  }\n"
                            "  use rule.go.executable { sources = fb.sources }\n}\n");
    auto r = run({"svc"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"svc/jolt.build:", "the task \"svc\"", "the schema \"svc/msg/monster.fbs\"", "the namespace \"game.data\"",
                          "the package \"msg\""}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(ranJob(r, "flatbuffers.generate")) << printed;
}

// With grpc = true, a schema that declares no rpc_service isn't checked
// against the Go package: its namespace may be any (FLATBUF-001 rule 8).
// The module's go.mod doesn't require google.golang.org/grpc, so the
// program doesn't build, as in FLATBUF001_GrpcServicesForGo.
TEST_F(FlatbuffersGoTest, FLATBUF001_S10_WithGrpcASchemaWithoutAnRpcServiceIsntCheckedAgainstTheGoPackage) {
    write("svc/msg/types.fbs", "namespace game.data;\n\ntable T { x: int; }\n");
    write("svc/msg/monster.fbs", "namespace game.msg;\n\ntable Monster { name: string; hp: short = 100; }\n\n"
                                 "rpc_service Greeter { Say(Monster): Monster; }\n");
    write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/types.fbs\", \"msg/monster.fbs\"]\n    package = \"msg\"\n"
                            "    grpc    = true\n  }\n  use rule.go.executable { sources = fb.sources }\n}\n");
    auto r = run({"svc"});
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    EXPECT_TRUE(command(*gen[0]).starts_with("${host.flatc}\n--go\n--grpc\n")) << command(*gen[0]);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"msg/types_generated.go", "msg/monster_generated.go", "msg/Greeter_grpc.go"}));
    const JobInfo* ran = ranJob(r, "flatbuffers.generate");
    ASSERT_TRUE(ran) << errors(r) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r);
}

// With --go-namespace in flags, a gRPC schema's namespace is checked
// against that name, which flatc names the package after (FLATBUF-001
// rule 8).
TEST_F(FlatbuffersGoTest, FLATBUF001_S11_WithGoNamespaceInFlagsAGrpcSchemasNamespaceIsCheckedAgainstThatName) {
    write("svc/msg/monster.fbs", "namespace game.data;\n\ntable Monster { name: string; hp: short = 100; }\n\n"
                                 "rpc_service Greeter { Say(Monster): Monster; }\n");
    write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"msg\"\n    grpc    = true\n"
                            "    flags   = [\"--go-namespace\", \"data\"]\n  }\n  use rule.go.executable { sources = fb.sources }\n}\n");
    auto r = run({"svc"});
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    const std::string cmd = command(*gen[0]);
    const auto own = cmd.find("--go-namespace\nmsg\n");
    const auto flag = cmd.find("--go-namespace\ndata\n");
    ASSERT_NE(own, std::string::npos) << cmd;
    ASSERT_NE(flag, std::string::npos) << cmd;
    EXPECT_LT(own, flag) << cmd;
    const JobInfo* ran = ranJob(r, "flatbuffers.generate");
    ASSERT_TRUE(ran) << errors(r) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r);
    // The generated Go is in the package data.
    std::string generated;
    for (const auto& dir : {Join(ws, ".jolt"), cache}) {
        for (const auto& rel : WalkTree(dir)) {
            if (rel.ends_with("msg/monster_generated.go") || rel.ends_with("msg/Greeter_grpc.go")) generated += ReadFile(Join(dir, rel));
        }
    }
    ASSERT_FALSE(generated.empty());
    EXPECT_NE(generated.find("\npackage data\n"), std::string::npos) << generated.substr(0, 400);
    EXPECT_EQ(generated.find("\npackage msg\n"), std::string::npos) << generated.substr(0, 400);
}

// With grpc = true, a schema that declares an rpc_service and no namespace
// is an evaluation error naming the schema (FLATBUF-001 rule 8).
TEST_F(FlatbuffersGoTest, FLATBUF001_S12_AGrpcSchemaWithoutANamespaceIsAnEvaluationError) {
    write("svc/msg/monster.fbs", "table Monster { name: string; hp: short = 100; }\n\nroot_type Monster;\n\nrpc_service Greeter { Say(Monster): Monster; }\n");
    write("svc/jolt.build", "task svc {\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"msg\"\n    grpc    = true\n  }\n"
                            "  use rule.go.executable { sources = fb.sources }\n}\n");
    auto r = run({"svc"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"svc/jolt.build:", "the task \"svc\"", "the schema \"svc/msg/monster.fbs\" declares no namespace", "the package \"msg\""}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(ranJob(r, "flatbuffers.generate")) << printed;
}

// The Go module in a subdirectory of the task: rule.flatbuffers.go's module
// comes from go.module, as rule.go.executable's does, and package, which is
// resolved against it, places the generated files below the module
// (FLATBUF-001 rule 2, PROTO-002 rule 1).
TEST_F(FlatbuffersGoTest, FLATBUF001_S14_TheGoModuleInASubdirectoryOfTheTask) {
    for (const char* f : {"svc/go.mod", "svc/go.sum", "svc/main.go"}) {
        const std::string text = ReadFile(Join(ws, f));
        Remove(Join(ws, f));
        write(std::string("svc/go/") + (f + 4), text);
    }
    write("svc/jolt.build", "task svc {\n  go.module = \"go\"\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"go/msg\"\n  }\n"
                            "  use rule.go.executable { sources = fb.sources }\n}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // fb.sources holds msg/monster_generated.go, its path below the module
    // svc/go.
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"msg/monster_generated.go"}));
    EXPECT_NE(command(*gen[0]).find("-o\n${out}/msg\n"), std::string::npos) << command(*gen[0]);
    // The go.build job builds the module svc/go, with it added to
    // svc/go/msg through -overlay.
    auto build = jobs(r, "go.build");
    ASSERT_EQ(build.size(), 1u);
    auto module = build[0]->fields.find("module");
    ASSERT_NE(module, build[0]->fields.end());
    EXPECT_EQ(jolt::dsl::Value(module->second).text, "svc/go");
    EXPECT_NE(command(*build[0]).find("--overlay=msg/monster_generated.go="), std::string::npos) << command(*build[0]);
    // The program, named after the package's directory svc/go (GO-001).
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/svc/bin/go")}).value_or("(failed)"), "jolt 7\n");

    // A package outside the module is an evaluation error naming the task,
    // the package and the module.
    write("svc/jolt.build", "task svc {\n  go.module = \"go\"\n  fb = use rule.flatbuffers.go {\n    schemas = [\"msg/monster.fbs\"]\n    package = \"msg\"\n  }\n"
                            "  use rule.go.executable { sources = fb.sources }\n}\n");
    r = run({"svc"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"svc/jolt.build:", "the task \"svc\"", "the package \"svc/msg\"", "the module \"svc/go\""}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// ---- Rust

namespace {

// Sends static.crates.io's requests to the test's registry (as in
// rust_test.cpp).
class ToRegistry : public gopp::http::RoundTripper {
public:
    ToRegistry(gopp::ptr<gopp::http::RoundTripper> inner, std::string host) : inner_(std::move(inner)), host_(std::move(host)) {}
    std::pair<gopp::ptr<gopp::http::Response>, gopp::error> RoundTrip(gopp::http::Request& r) override {
        if (r.URL.Host == "static.crates.io") {
            r.URL.Host = gopp::string(host_);
            r.Host = gopp::string(host_);
        }
        return inner_->RoundTrip(r);
    }

private:
    gopp::ptr<gopp::http::RoundTripper> inner_;
    std::string host_;
};

// FLATBUF-001-S03's crate: it includes the generated monster_generated.rs,
// round-trips a Monster through the crate flatbuffers and prints the
// directory it included it from.
const char* rustMain = R"(include!(concat!(env!("JOLT_GENERATED_DIR"), "/monster_generated.rs"));

fn main() {
    let mut b = flatbuffers::FlatBufferBuilder::new();
    let name = b.create_string("jolt");
    let m = msg::Monster::create(&mut b, &msg::MonsterArgs { name: Some(name), hp: 7 });
    msg::finish_monster_buffer(&mut b, m);
    let back = msg::root_as_monster(b.finished_data()).unwrap();
    println!("{} {}", back.name().unwrap(), back.hp());
    println!("{}", env!("JOLT_GENERATED_DIR"));
}
)";

class FlatbuffersRustTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    std::map<std::string, std::string> served;  // by path; others are 404

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"flatc", "rustc", "cargo"}) {
            if (!OnPath(p)) GTEST_SKIP() << "no " << p << " on PATH: rule.flatbuffers.rust isn't tested (FLATBUF-001)";
        }
        const std::string crates(gopp::os::Getenv("JOLT_TEST_RUST_FLATBUFFERS").view());
        if (crates.empty() || !Exists(Join(crates, "Cargo.lock"))) {
            GTEST_SKIP() << "no JOLT_TEST_RUST_FLATBUFFERS, the crates of the Rust FlatBuffers runtime (shell.nix): rule.flatbuffers.rust isn't "
                            "tested (FLATBUF-001)";
        }
        // The registry, which serves the crates that Cargo.lock locks,
        // <name>-<version>.crate, at /crates/<name>/<name>-<version>.crate.
        for (const auto& file : ReadDirNames(Join(crates, "crates"))) {
            std::size_t dash = std::string::npos;
            for (std::size_t k = 0; k + 1 < file.size(); ++k) {
                if (file[k] == '-' && file[k + 1] >= '0' && file[k + 1] <= '9') dash = k;
            }
            if (dash == std::string::npos) continue;
            served["/crates/" + file.substr(0, dash) + "/" + file] = ReadFile(Join(crates, "crates", file));
        }
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            auto it = served.find(r.URL.Path.str());
            if (it == served.end()) {
                w.WriteHeader(404);
                gopp::io::WriteString(w, "not found");
                return;
            }
            gopp::io::WriteString(w, it->second);
        }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "flatbuffersrust-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        // A Rust program links with the configuration's C/C++ toolchain: in
        // the Nix shell the glibc gcc of the gnu target (RUST-001).
        std::string cxx = "gcc", defs = "# none\n";
        if (auto gnu = OnPath("x86_64-unknown-linux-gnu-gcc")) {
            const std::string gcc = Canonical(*gnu);
            cxx = "gnu";
            defs = "toolchain gnu : gcc {\n  cc  = \"" + gcc + "\"\n  cxx = \"" + Join(gcc.substr(0, gcc.rfind('/')), "g++") + "\"\n}\n";
        }
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = [\"" +
                                    cxx + "\", \"rust\"]\n}\n");
        write("rules/toolchains.rules", defs);
        // FLATBUF-001-S03's task tool; tool/Cargo.lock locks flatbuffers.
        // generated is a list of at most one directory (RUST-001).
        write("tool/jolt.build", "task tool {\n  fb = use rule.flatbuffers.rust { schemas = [\"msg/monster.fbs\"] }\n"
                                 "  use rule.rust.executable { generated = [fb.dir] }\n}\n");
        write("tool/Cargo.toml", ReadFile(Join(crates, "Cargo.toml")));
        write("tool/Cargo.lock", ReadFile(Join(crates, "Cargo.lock")));
        write("tool/src/main.rs", rustMain);
        write("tool/msg/monster.fbs", monsterFbs);
    }
    void TearDown() override {
        if (server) server->Close();
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = gopp::make_ptr<ToRegistry>(server->Client().Transport, server->URL.str().substr(std::string_view("https://").size()));
        o.http.waits = {};
        return RunSession(o);
    }
};

}  // namespace

TEST_F(FlatbuffersRustTest, FLATBUF001_S03_GeneratedRustIsIncludedByTheCrate) {
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // flatc runs with --rust into the directory rust/.
    auto gen = jobs(r, "flatbuffers.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(command(*gen[0]), "${host.flatc}\n--rust\n-o\n${out}/rust\n-I\ntool/msg\ntool/msg/monster.fbs\n");
    EXPECT_EQ(gen[0]->outputs, std::vector<std::string>{"rust/"});
    // The rust.build job reads fb.dir, which it names to the helper for
    // JOLT_GENERATED_DIR.
    auto build = jobs(r, "rust.build");
    ASSERT_EQ(build.size(), 1u);
    EXPECT_TRUE(std::any_of(build[0]->inputs.begin(), build[0]->inputs.end(),
                            [&](const jolt::dsl::Value& v) { return v.text == "rust/" && v.producer == gen[0]->id; }));
    EXPECT_NE(command(*build[0]).find("--generated=rust/\n"), std::string::npos) << command(*build[0]);
    // JOLT_GENERATED_DIR named the directory of monster_generated.rs, which
    // the crate included.
    const std::string out = jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/tool/bin/tool")}).value_or("(failed)");
    ASSERT_TRUE(out.starts_with("jolt 7\n")) << out;
    EXPECT_TRUE(out.ends_with("/rust\n")) << out;
}
