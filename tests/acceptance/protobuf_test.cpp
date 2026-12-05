// End-to-end tests of rule.protobuf.cxx, rule.protobuf.go and
// rule.protobuf.rust (PROTO-001, PROTO-002, PROTO-003): protoc and its
// plugins generate code that rule.cxx.library compiles and a program links
// against static protobuf and gRPC libraries, Go that go build reads
// through -overlay with the Go protobuf runtime from a module proxy
// implemented in the test program, and Rust that a crate includes from
// JOLT_GENERATED_DIR, built with prost's crates from a registry implemented
// in the test program. nix-shell provides protoc, its plugins, the
// libraries (through PKG_CONFIG_PATH), the Go runtime's source and prost's
// crates (shell.nix); without one of them, the tests that need it skip
// with a message naming it.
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

// The protobuf runtime and gRPC, as static libraries described by
// pkg-config modules (PKGCONFIG-002); and a rule that copies a program, for
// tasks whose bin artifact's program is a copy of protoc or a plugin.
const char* rulesText = R"(syslib protobuf { pkgconfig = "protobuf" }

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

// PROTO-001's Background.
const char* apiBuild = R"(task api {
  pb = use rule.protobuf.cxx { protos = ["api.proto"] }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
)";

const char* apiProto = "syntax = \"proto3\";\npackage api;\nmessage Hello { string name = 1; }\n";

const char* appMain = R"(#include "api.pb.h"
#include <cstdio>
#include <string>
int main() {
    api::Hello h;
    h.set_name("jolt");
    std::string bytes;
    h.SerializeToString(&bytes);
    api::Hello back;
    back.ParseFromString(bytes);
    std::printf("%s\n", back.name().c_str());
}
)";

class ProtobufTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed, savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("protoc")) GTEST_SKIP() << "no protoc on PATH: rule.protobuf.cxx isn't tested (PROTO-001)";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "protobuf-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        write("api/jolt.build", apiBuild);
        write("api/api.proto", apiProto);
        write("app/jolt.build", "task app {\n  requires = [api]\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", appMain);
    }
    void TearDown() override {
        if (!savedPath.empty()) gopp::os::Setenv("PATH", savedPath);
        if (!base.empty()) RemoveAll(base);
    }
    // Skips a test that links against the module's static libraries without them.
    bool needModule(const std::string& module) {
        if (pkgconfigModule(module)) return true;
        return false;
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
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The jobs of a kind that the task instances declare.
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& instance, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static std::string command(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) s += plain(a) + "\n";
        return s;
    }
    // The sources of a task instance's compiles.
    static std::vector<std::string> compiled(const SessionResult& r, const std::string& instance) {
        std::vector<std::string> out;
        for (const auto* j : jobs(r, instance, "cxx.compile")) out.push_back(jolt::dsl::Value(j->fields.at("source")).text);
        return out;
    }
    static const JobInfo* ranJob(const SessionResult& r, const std::string& part) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(part) != std::string::npos) return &j;
        }
        return nullptr;
    }
    std::string program(const std::string& task, const std::string& name) {
        return jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc", task, "bin", name)}).value_or("(failed)");
    }
    // A copy of a program on PATH in the workspace, as a task builds it.
    void copyProgram(const std::string& name, const std::string& task) {
        auto p = OnPath(name);
        ASSERT_TRUE(p) << name;
        MkdirAll(Join(ws, "tools"));
        ASSERT_TRUE(CopyFile(Canonical(*p), Join(ws, "tools", name + ".real")));
        write("tools/jolt.build", (Exists(Join(ws, "tools/jolt.build")) ? ReadFile(Join(ws, "tools/jolt.build")) : std::string()) +
                                      std::format("task {} {{\n  use rule.copied {{\n    program = \"{}.real\"\n    name    = \"{}\"\n  }}\n}}\n", task, name, name));
    }
};

bool contains(const std::vector<std::string>& v, const std::string& suffix) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& s) { return s.ends_with(suffix); });
}

}  // namespace

TEST_F(ProtobufTest, PROTO001_S01_ProtocGeneratesCxxThatTheLibraryCompiles) {
    if (!needModule("protobuf")) GTEST_SKIP() << "no pkg-config module protobuf on PKG_CONFIG_PATH: the generated code isn't linked (PROTO-001)";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // One protobuf.generate job runs protoc --cpp_out for api/api.proto.
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    const std::string cmd = command(*gen[0]);
    EXPECT_TRUE(cmd.starts_with("${host.protoc}\n")) << cmd;
    for (const char* s : {"--cpp_out=${out}/cpp\n", "api/api.proto\n"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/api.pb.cc", "cpp/api.pb.h"}));
    EXPECT_NE(std::find(gen[0]->hosts.begin(), gen[0]->hosts.end(), "protoc"), gen[0]->hosts.end());
    // The library compiles api.pb.cc, and app, which requires api,
    // includes api.pb.h and links the runtime.
    EXPECT_TRUE(contains(compiled(r, "api@linux-amd64-gcc"), "cpp/api.pb.cc"));
    EXPECT_EQ(program("app", "app"), "jolt\n");
}

TEST_F(ProtobufTest, PROTO001_S02_GrpcServicesAreGeneratedWithGrpcTrue) {
    if (!OnPath("grpc_cpp_plugin")) GTEST_SKIP() << "no grpc_cpp_plugin on PATH: gRPC services aren't tested (PROTO-001)";
    if (!needModule("grpc++")) GTEST_SKIP() << "no pkg-config module grpc++ on PKG_CONFIG_PATH: the generated code isn't linked (PROTO-001)";
    write("api/jolt.build", R"(task api {
  pb = use rule.protobuf.cxx {
    protos = ["api.proto"]
    grpc   = true
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf, syslib.grpc]
  export headers { incpaths += pb.incpaths }
}
)");
    write("api/api.proto", std::string(apiProto) + "service Greeter { rpc Say(Hello) returns (Hello); }\n");
    write("app/main.cpp", R"(#include "api.grpc.pb.h"
#include <grpcpp/grpcpp.h>
#include <cstdio>
int main() {
    auto channel = grpc::CreateChannel("localhost:1", grpc::InsecureChannelCredentials());
    auto stub = api::Greeter::NewStub(channel);
    std::printf("%s\n", stub ? "stub" : "none");
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    const std::string cmd = command(*gen[0]);
    for (const char* s : {"--plugin=protoc-gen-grpc=${host.grpc_cpp_plugin}\n", "--grpc_out=${out}/cpp\n"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_NE(std::find(gen[0]->hosts.begin(), gen[0]->hosts.end(), "grpc_cpp_plugin"), gen[0]->hosts.end());
    // pb.sources holds api.grpc.pb.cc, which the library compiles.
    EXPECT_TRUE(contains(compiled(r, "api@linux-amd64-gcc"), "cpp/api.grpc.pb.cc"));
    EXPECT_EQ(program("app", "app"), "stub\n");
}

TEST_F(ProtobufTest, PROTO001_WithoutGrpcThePluginIsntNeeded) {
    if (!needModule("protobuf")) GTEST_SKIP() << "no pkg-config module protobuf on PKG_CONFIG_PATH: the generated code isn't compiled (PROTO-001)";
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    // Its fingerprint doesn't include grpc_cpp_plugin, and a machine without it can run it.
    EXPECT_EQ(std::find(gen[0]->hosts.begin(), gen[0]->hosts.end(), "grpc_cpp_plugin"), gen[0]->hosts.end());
    EXPECT_EQ(command(*gen[0]).find("grpc"), std::string::npos);
}

TEST_F(ProtobufTest, PROTO001_S03_ProtocFromATaskInsteadOfTheMachine) {
    if (!needModule("protobuf")) GTEST_SKIP() << "no pkg-config module protobuf on PKG_CONFIG_PATH: the generated code isn't compiled (PROTO-001)";
    copyProgram("protoc", "protobuf.tools");
    write("api/jolt.build", R"(task api {
  pb = use rule.protobuf.cxx {
    protos = ["api.proto"]
    protoc = task protobuf.tools@exec
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
)");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    // It runs the staged protoc of protobuf.tools, not the host program.
    EXPECT_TRUE(command(*gen[0]).starts_with("${tool:protoc}\n")) << command(*gen[0]);
    EXPECT_EQ(std::find(gen[0]->hosts.begin(), gen[0]->hosts.end(), "protoc"), gen[0]->hosts.end());
    EXPECT_NE(std::find(gen[0]->tools.begin(), gen[0]->tools.end(), "protoc"), gen[0]->tools.end());
    // After the job that produces the bin artifact of protobuf.tools.
    const JobInfo* copy = ranJob(r, "protobuf.tools@");
    const JobInfo* generate = ranJob(r, "protobuf.generate");
    ASSERT_TRUE(copy && generate) << printed;
    EXPECT_GT(generate->started, copy->finished);
}

TEST_F(ProtobufTest, PROTO001_S04_AProtoThatDoesntCompileFailsTheJob) {
    write("api/api.proto", "syntax = \"proto3\";\npackage api;\nmessage Hello { string name = ; }\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    for (const char* s : {"protobuf.generate", "protoc exited with code 1", "api/api.proto:3:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(ProtobufTest, PROTO001_EmptyProtosIsAnErrorNamingTheTask) {
    write("api/jolt.build", "task api {\n  pb = use rule.protobuf.cxx { protos = [] }\n  use rule.cxx.library { use pb }\n}\n");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"api/jolt.build:2:", "the task \"api\"", "protos"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(ProtobufTest, PROTO001_S05_ImportsFromADependencysProtoFiles) {
    if (!needModule("protobuf")) GTEST_SKIP() << "no pkg-config module protobuf on PKG_CONFIG_PATH: the generated code isn't linked (PROTO-001)";
    // proto/ is the import path of common's .proto files, as
    // proto/common/types.proto is imported as common/types.proto.
    write("proto/jolt.build", R"(task common {
  pb = use rule.protobuf.cxx {
    protos       = ["common/types.proto"]
    import_paths = ["."]
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
)");
    write("proto/common/types.proto", "syntax = \"proto3\";\npackage common;\nmessage Id { int64 value = 1; }\n");
    write("api/api.proto", "syntax = \"proto3\";\npackage api;\nimport \"common/types.proto\";\nmessage Hello { string name = 1; common.Id id = 2; }\n");
    write("api/jolt.build", std::string(apiBuild).replace(std::string(apiBuild).find("[syslib.protobuf]"), 17, "[syslib.protobuf, common]"));
    auto r = run({"app"});
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    std::string inputs;
    for (const auto& in : gen[0]->inputs) inputs += in.String() + "\n";
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << command(*gen[0]) << inputs;
    // protoc runs with -I for the .proto files of common, and generates
    // only api.pb.cc and api.pb.h.
    const std::string cmd = command(*gen[0]);
    EXPECT_NE(cmd.find("-Iproto\n"), std::string::npos) << cmd;  // common's import path
    EXPECT_NE(cmd.find("-Iapi\n"), std::string::npos) << cmd;
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/api.pb.cc", "cpp/api.pb.h"}));
    bool readsCommon = false;
    for (const auto& in : gen[0]->inputs) readsCommon |= in.text == "proto/common/types.proto";
    EXPECT_TRUE(readsCommon);
    EXPECT_EQ(program("app", "app"), "jolt\n");
}

// The proto artifact is transitive, except through a private dependency,
// like headers (PROTO-001 rule 3, DSL-009 rule 7).
TEST_F(ProtobufTest, PROTO001_S07_ImportsThroughADependencysDependency) {
    if (!needModule("protobuf")) GTEST_SKIP() << "no pkg-config module protobuf on PKG_CONFIG_PATH: the generated code isn't compiled (PROTO-001)";
    // Each task's library compiles what it generates, so that its
    // protobuf.generate job runs.
    auto task = [&](const std::string& name, const std::string& requires_) {
        write(name + "/jolt.build", std::format("task {} {{\n  pb = use rule.protobuf.cxx {{ protos = [\"{}.proto\"] }}\n  use rule.cxx.library {{ use pb }}\n"
                                                "  requires = [syslib.protobuf{}]\n  export headers {{ incpaths += pb.incpaths }}\n}}\n",
                                                name, name, requires_.empty() ? std::string() : ", " + requires_));
    };
    task("a", "b");
    task("b", "c");
    task("c", "");
    write("a/a.proto", "syntax = \"proto3\";\npackage a;\nimport \"b.proto\";\nmessage A { b.B b = 1; }\n");
    write("b/b.proto", "syntax = \"proto3\";\npackage b;\nimport \"c.proto\";\nmessage B { c.C c = 1; }\n");
    write("c/c.proto", "syntax = \"proto3\";\npackage c;\nmessage C { int64 value = 1; }\n");
    auto r = run({"a"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "a@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    // protoc runs with -I for the .proto files of b and of c, and generates
    // only a.pb.cc and a.pb.h.
    const std::string cmd = command(*gen[0]);
    for (const char* s : {"-Ia\n", "-Ib\n", "-Ic\n"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/a.pb.cc", "cpp/a.pb.h"}));
    bool readsC = false;
    for (const auto& in : gen[0]->inputs) readsC |= in.text == "c/c.proto";
    EXPECT_TRUE(readsC);

    // Through a private dependency, c's proto artifact isn't passed on: a
    // doesn't see it, and b.proto's import of c.proto isn't found.
    task("b", "private c");
    r = run({"a"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    gen = jobs(r, "a@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    EXPECT_EQ(command(*gen[0]).find("-Ic\n"), std::string::npos) << command(*gen[0]);
    EXPECT_NE(errors(r).find("c.proto"), std::string::npos) << errors(r);
}

// A .proto file of another task's directory that no proto artifact of a
// dependency publishes isn't readable: importing it fails the job with
// protoc's error naming the import (PROTO-001 rules 3 and 5).
TEST_F(ProtobufTest, PROTO001_S08_ImportingAProtoFileThatNoDependencyPublishesFailsTheJob) {
    write("common/jolt.build", "task common {\n}\n");
    write("common/types.proto", "syntax = \"proto3\";\npackage common;\nmessage Id { int64 value = 1; }\n");
    // The library compiles what api generates, so that its job runs.
    write("api/jolt.build", std::string(apiBuild).replace(std::string(apiBuild).find("[syslib.protobuf]"), 17, "[syslib.protobuf, common]"));
    write("api/api.proto", "syntax = \"proto3\";\npackage api;\nimport \"common/types.proto\";\nmessage Hello { common.Id id = 1; }\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    for (const auto& in : gen[0]->inputs) EXPECT_NE(in.text, "common/types.proto");
    // protoc tried to read the file, which exists in the workspace: a
    // sandbox violation that fails the job (SANDBOX-001 rule 6), and its
    // output names the import as not found.
    const std::string e = errors(r);
    EXPECT_NE(e.find("api@linux-amd64-gcc protobuf.generate"), std::string::npos) << e;
    EXPECT_NE(e.find("read " + Join(ws, "common/types.proto")), std::string::npos) << e;
    for (const char* s : {"common/types.proto", "not found"}) {
        EXPECT_NE(printed.find(s), std::string::npos) << s << "\n" << printed;
    }
}

// A wide import path doesn't make another task's .proto files readable:
// of the files below import_paths, only those in the task's directory are,
// and importing one of another directory fails the job with protoc's error
// naming the import (PROTO-001 rules 3 and 5).
TEST_F(ProtobufTest, PROTO001_S09_AWideImportPathDoesntMakeAnotherTasksProtoFilesReadable) {
    write("common/jolt.build", "task common {\n}\n");
    write("common/types.proto", "syntax = \"proto3\";\npackage common;\nmessage Id { int64 value = 1; }\n");
    // The library compiles what api generates, so that its job runs.
    write("api/jolt.build", R"(task api {
  pb = use rule.protobuf.cxx {
    protos       = ["api.proto"]
    import_paths = [".."]
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
)");
    write("api/api.proto", "syntax = \"proto3\";\npackage api;\nimport \"common/types.proto\";\nmessage Hello { common.Id id = 1; }\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    bool readsOwn = false;
    for (const auto& in : gen[0]->inputs) {
        EXPECT_NE(in.text, "common/types.proto");
        readsOwn |= in.text == "api/api.proto";
    }
    EXPECT_TRUE(readsOwn);
    // protoc tried to read the file, which exists in the workspace: a
    // sandbox violation that fails the job (SANDBOX-001 rule 6), and its
    // output names the import as not found.
    const std::string e = errors(r);
    EXPECT_NE(e.find("api@linux-amd64-gcc protobuf.generate"), std::string::npos) << e;
    EXPECT_NE(e.find("read " + Join(ws, "common/types.proto")), std::string::npos) << e;
    for (const char* s : {"common/types.proto", "not found"}) {
        EXPECT_NE(printed.find(s), std::string::npos) << s << "\n" << printed;
    }
}

// rule.protobuf.go's module names the root of a Go module and takes
// workspace paths only: a directory a job of the task produces, given in
// its use block, or one of a dependency's artifact, given as go.module in
// task scope, is an evaluation error naming the rule, the param and the
// location (PROTO-002 rule 1, DSL-008 rule 36).
TEST_F(ProtobufTest, PROTO002_APathAJobProducesIsAnErrorForModule) {
    const std::string http = "use rule.http.get {\n    url    = \"https://files.example/svc.tar.gz\"\n    sha256 = \"" + std::string(64, 'a') + "\"\n  }\n";
    write("srcs/jolt.build", "task srcs {\n  " + http + "}\n");
    write("svc/api/api.proto", apiProto);
    const std::string pb = "  pb = use rule.protobuf.go {\n    protos  = [\"api/api.proto\"]\n";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"task svc {\n  src = " + http + pb + "    module  = src.dir\n    package = \"api\"\n  }\n}\n", "svc/jolt.build:8:"},
        {"task svc {\n  requires  = [srcs]\n  go.module = srcs.download.dir\n" + pb + "    package = \"api\"\n  }\n}\n", "svc/jolt.build:3:"}};
    for (const auto& [build, line] : cases) {
        SCOPED_TRACE(build);
        write("svc/jolt.build", build);
        auto r = run({"svc"});
        EXPECT_NE(r.exit_code, 0);
        const std::string e = errors(r);
        for (const std::string& s : {std::string("rule.protobuf.go"), std::string("\"module\" (go.module)"), line, std::string("workspace paths only")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
        for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
    }
}

TEST_F(ProtobufTest, PROTO001_S06_TheGrpcPluginFromATaskSetInTaskScope) {
    if (!OnPath("grpc_cpp_plugin")) GTEST_SKIP() << "no grpc_cpp_plugin on PATH: gRPC services aren't tested (PROTO-001)";
    if (!needModule("grpc++")) GTEST_SKIP() << "no pkg-config module grpc++ on PKG_CONFIG_PATH: the generated code isn't compiled (PROTO-001)";
    copyProgram("grpc_cpp_plugin", "grpc.plugin");
    write("api/jolt.build", R"(task api {
  pb = use rule.protobuf.cxx {
    protos = ["api.proto"]
    grpc   = true
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf, syslib.grpc]

  protobuf.grpc_cpp_plugin = task grpc.plugin@exec
  export headers { incpaths += pb.incpaths }
}
)");
    write("api/api.proto", std::string(apiProto) + "service Greeter { rpc Say(Hello) returns (Hello); }\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    // The host program protoc, with the staged grpc_cpp_plugin of grpc.plugin.
    const std::string cmd = command(*gen[0]);
    EXPECT_TRUE(cmd.starts_with("${host.protoc}\n")) << cmd;
    EXPECT_NE(cmd.find("--plugin=protoc-gen-grpc=${tool:grpc_cpp_plugin}\n"), std::string::npos) << cmd;
    EXPECT_EQ(std::find(gen[0]->hosts.begin(), gen[0]->hosts.end(), "grpc_cpp_plugin"), gen[0]->hosts.end());
    EXPECT_TRUE(contains(compiled(r, "api@linux-amd64-gcc"), "cpp/api.grpc.pb.cc"));
}

// With grpc, only a .proto file that declares a service has gRPC files:
// types.proto, which declares none, has none among the job's outputs or
// pb.sources, and the library compiles the rest (PROTO-001 rule 4).
TEST_F(ProtobufTest, PROTO001_S10_WithGrpcOnlyAProtoThatDeclaresAServiceHasGrpcFiles) {
    if (!OnPath("grpc_cpp_plugin")) GTEST_SKIP() << "no grpc_cpp_plugin on PATH: gRPC services aren't tested (PROTO-001)";
    if (!needModule("grpc++")) GTEST_SKIP() << "no pkg-config module grpc++ on PKG_CONFIG_PATH: the generated code isn't linked (PROTO-001)";
    write("api/jolt.build", R"(task api {
  pb = use rule.protobuf.cxx {
    protos = ["types.proto", "api.proto"]
    grpc   = true
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf, syslib.grpc]
  export headers { incpaths += pb.incpaths }
}
)");
    write("api/types.proto", "syntax = \"proto3\";\npackage api;\n// A service in a comment isn't one: service Old { }\nmessage Person { string name = 1; }\n");
    write("api/api.proto", "syntax = \"proto3\";\npackage api;\nimport \"types.proto\";\nmessage Hello { Person person = 1; }\n"
                           "service Greeter { rpc Say(Hello) returns (Hello); }\n");
    write("app/main.cpp", R"(#include "api.grpc.pb.h"
#include <grpcpp/grpcpp.h>
#include <cstdio>
int main() {
    api::Hello h;
    h.mutable_person()->set_name("jolt");
    auto channel = grpc::CreateChannel("localhost:1", grpc::InsecureChannelCredentials());
    auto stub = api::Greeter::NewStub(channel);
    std::printf("%s %s\n", h.person().name().c_str(), stub ? "stub" : "none");
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/types.pb.cc", "cpp/types.pb.h", "cpp/api.pb.cc", "cpp/api.pb.h", "cpp/api.grpc.pb.cc",
                                                         "cpp/api.grpc.pb.h"}));
    const auto sources = compiled(r, "api@linux-amd64-gcc");
    for (const char* s : {"cpp/types.pb.cc", "cpp/api.pb.cc", "cpp/api.grpc.pb.cc"}) EXPECT_TRUE(contains(sources, s)) << s;
    EXPECT_FALSE(contains(sources, "cpp/types.grpc.pb.cc"));
    EXPECT_EQ(program("app", "app"), "jolt stub\n");
}

// With grpc, a .proto file that a job produces, a dependency's or the
// task's own, is an evaluation error naming it and the param grpc: its
// service declarations can't be read when the task is evaluated, which is
// checked first (PROTO-001 rule 4).
TEST_F(ProtobufTest, PROTO001_S11_GrpcWithAProtoADependencyGeneratesIsAnEvaluationError) {
    // The job writes api.proto itself: an input of a workspace rule's job
    // is relative to the rule file (DSL-002).
    write("build/rules/gen.rules", R"(rule gen.proto {
  use host.jtcopy
  job {
    outputs = ["api.proto"]
    run     = ["${host.jtcopy}", "__jolt-test", "tree", "${out}", "api.proto=syntax = 'proto3'; package api; message Hello { string name = 1; } service Greeter { rpc Say(Hello) returns (Hello); }"]
  }
  provides protos = outputs(".proto")
}
)");
    write("protogen/jolt.build", "task protogen {\n  pg = use rule.gen.proto\n  export protos { files = pg.protos }\n}\n");
    const std::string grpc = "  pb = use rule.protobuf.cxx {\n    protos = protogen.protos.files\n    grpc   = true\n  }\n";
    write("api/jolt.build", "task api {\n  requires = [protogen]\n" + grpc + "}\n");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:", "the task \"api\"", "grpc (protobuf.grpc) = true", "the .proto file \"api.proto\"", "a file a job produces"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(ranJob(r, "protobuf.generate")) << printed;
    EXPECT_FALSE(ranJob(r, "protogen@")) << printed;
    // The task's own generated .proto file too.
    write("api/jolt.build", "task api {\n  pg = use rule.gen.proto\n  pb = use rule.protobuf.cxx {\n    protos = pg.protos\n    grpc   = true\n  }\n}\n");
    r = run({"api"});
    EXPECT_NE(r.exit_code, 0);
    e = errors(r);
    for (const char* s : {"api/jolt.build:", "grpc (protobuf.grpc) = true", "the .proto file \"api.proto\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(ranJob(r, "api@")) << printed;
    // Without grpc, it is compiled as any other, with the default
    // import_paths, the dir of each of protos: the top of protogen's job's
    // output, still produced by that job (PROTO-001 rule 4, DSL-002 rule 6).
    write("api/jolt.build", "task api {\n  requires = [protogen]\n  pb = use rule.protobuf.cxx { protos = protogen.protos.files }\n  export headers { incpaths += pb.incpaths }\n}\n");
    r = run({"api"});
    EXPECT_EQ(errors(r).find("grpc"), std::string::npos) << errors(r);
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/api.pb.cc", "cpp/api.pb.h"}));
    EXPECT_TRUE(ranJob(r, "protogen@")) << printed;
    EXPECT_TRUE(ranJob(r, "protobuf.generate")) << printed;
}

// The dir of a .proto file a job of the task produces is the directory
// that holds it in that job's output, still produced by that job: with the
// default import_paths, protobuf.generate reads it as that job's output,
// where api.proto imports types.proto beside it, and is compiled as any
// other (DSL-002 rule 6, S10; PROTO-001 rules 2 and 4).
TEST_F(ProtobufTest, DSL002_S10_TheDirOfAFileAJobProducesIsADirectoryOfThatJobsOutput) {
    write("build/rules/gen.rules", R"(rule gen.proto {
  use host.jtcopy
  job {
    outputs = ["gen/types.proto", "gen/api.proto"]
    run     = ["${host.jtcopy}", "__jolt-test", "tree", "${out}", "gen/types.proto=syntax = 'proto3'; package api; message Person { string name = 1; }", "gen/api.proto=syntax = 'proto3'; package api; import 'types.proto'; message Hello { Person person = 1; }"]
  }
  provides protos = outputs(".proto")
}
)");
    const bool link = needModule("protobuf");
    write("api/jolt.build", std::string("task api {\n  pg = use rule.gen.proto\n  pb = use rule.protobuf.cxx { protos = pg.protos }\n") +
                                (link ? "  use rule.cxx.library { use pb }\n  requires = [syslib.protobuf]\n" : "") + "  export headers { incpaths += pb.incpaths }\n" +
                                "}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    // Its import path is the directory gen of the generating job's output.
    auto copy = jobs(r, "api@linux-amd64-gcc", "job");
    ASSERT_EQ(copy.size(), 1u);
    std::vector<std::pair<std::string, std::string>> includes;  // producer, path
    for (const auto& a : gen[0]->run) {
        if (a.segments.size() != 2 || plain(a).rfind("-I", 0) != 0) continue;
        if (a.segments[1].kind == jolt::dsl::Segment::Kind::path) includes.emplace_back(a.segments[1].producer, a.segments[1].text);
    }
    EXPECT_EQ(includes, (std::vector<std::pair<std::string, std::string>>{{copy[0]->id, "gen"}})) << command(*gen[0]);
    EXPECT_EQ(gen[0]->outputs, (std::vector<std::string>{"cpp/", "cpp/types.pb.cc", "cpp/types.pb.h", "cpp/api.pb.cc", "cpp/api.pb.h"}));
    EXPECT_TRUE(ranJob(r, "protobuf.generate")) << printed;
    if (link) {
        const auto sources = compiled(r, "api@linux-amd64-gcc");
        for (const char* s : {"cpp/types.pb.cc", "cpp/api.pb.cc"}) EXPECT_TRUE(contains(sources, s)) << s;
    }
}

// ---- PROTO-002: Go

namespace {

// The module zip of a module's source directory, as the module proxy
// protocol serves it: its files below <path>@<version>/, without nested
// modules and version control directories; and its files, by name, for
// its h1: hash.
std::string moduleZip(const std::string& dir, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& files) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto w = gopp::make_ptr<gopp::zip::Writer>(buf);
    std::vector<std::string> nested;
    const auto entries = WalkTree(dir);
    for (const auto& e : entries) {
        if (e.ends_with("/go.mod") || e.starts_with(".git/") || e == ".git") nested.push_back(e.ends_with("go.mod") ? e.substr(0, e.size() - 6) : ".git/");
    }
    for (const auto& e : entries) {
        if (!LstatIsRegular(Join(dir, e))) continue;
        if (std::any_of(nested.begin(), nested.end(), [&](const std::string& n) { return e.starts_with(n); })) continue;
        auto [fw, err] = w->Create(prefix + e);
        EXPECT_FALSE(err);
        files.emplace_back(prefix + e, ReadFile(Join(dir, e)));
        EXPECT_FALSE(gopp::io::WriteString(*fw, files.back().second).second);
    }
    EXPECT_FALSE(w->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

class ProtobufGoTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::string minor;  // the go on PATH's, as 1.26
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::map<std::string, std::string> served;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("protoc")) GTEST_SKIP() << "no protoc on PATH: rule.protobuf.go isn't tested (PROTO-002)";
        if (!OnPath("protoc-gen-go")) GTEST_SKIP() << "no protoc-gen-go on PATH: rule.protobuf.go isn't tested (PROTO-002)";
        auto v = jolt::ident::Output({"go", "env", "GOVERSION"});
        if (!v || !v->starts_with("go")) GTEST_SKIP() << "no go on PATH: rule.protobuf.go isn't tested (PROTO-002)";
        const std::string src(gopp::os::Getenv("JOLT_TEST_GO_PROTOBUF").view());
        const std::string version(gopp::os::Getenv("JOLT_TEST_GO_PROTOBUF_VERSION").view());
        if (src.empty() || version.empty() || !Exists(Join(src, "go.mod"))) {
            GTEST_SKIP() << "no JOLT_TEST_GO_PROTOBUF, the source of google.golang.org/protobuf (shell.nix): rule.protobuf.go isn't tested (PROTO-002)";
        }
        std::string ver = v->substr(2, v->find_first_of(" \n") - 2);
        minor = ver.substr(0, ver.find('.', ver.find('.') + 1));
        // The module proxy, which serves the Go protobuf runtime.
        std::vector<std::pair<std::string, std::string>> files;
        const std::string zip = moduleZip(src, "google.golang.org/protobuf@" + version + "/", files);
        const std::string mod = ReadFile(Join(src, "go.mod"));
        served["/google.golang.org/protobuf/@v/" + version + ".zip"] = zip;
        served["/google.golang.org/protobuf/@v/" + version + ".mod"] = mod;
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
                    "protobufgo-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"go1\"]\n}\n");
        write("rules/toolchains.rules", "toolchain go1 : go { version = \"" + minor + "\" }\n");
        // PROTO-002's Background.
        write("svc/jolt.build", "task svc {\n  pb = use rule.protobuf.go {\n    protos  = [\"api/api.proto\"]\n    package = \"api\"\n  }\n"
                                "  use rule.go.executable { sources = pb.sources }\n}\n");
        write("svc/go.mod", "module example.com/svc\n\ngo 1.23\n\nrequire google.golang.org/protobuf " + version + "\n");
        write("svc/go.sum", std::format("google.golang.org/protobuf {} {}\ngoogle.golang.org/protobuf {}/go.mod {}\n", version, std::get<0>(zipHash), version,
                                        jolt::golang::HashMod(mod)));
        write("svc/api/api.proto",
              "syntax = \"proto3\";\npackage api;\noption go_package = \"example.com/svc/api\";\nmessage Hello { string name = 1; }\n");
        write("svc/main.go", R"(package main

import (
	"fmt"

	"example.com/svc/api"
	"google.golang.org/protobuf/proto"
)

func main() {
	b, _ := proto.Marshal(&api.Hello{Name: "jolt"})
	var h api.Hello
	proto.Unmarshal(b, &h)
	fmt.Println(h.GetName())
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
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::string command(const SessionResult& r, const std::string& kind) {
        std::string out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind != kind) continue;
                for (const auto& a : j.run) out += plain(a) + "\n";
            }
        }
        return out;
    }
    static const jolt::dsl::DeclaredJob* job(const SessionResult& r, const std::string& kind) {
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == kind) return &j;
            }
        }
        return nullptr;
    }
    static const JobInfo* ranJob(const SessionResult& r, const std::string& part) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(part) != std::string::npos) return &j;
        }
        return nullptr;
    }
};

}  // namespace

TEST_F(ProtobufGoTest, PROTO002_S01_GeneratedGoBecomesPartOfTheProgramsPackage) {
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // One protobuf.generate job runs protoc --go_out with protoc-gen-go.
    const std::string gen = command(r, "protobuf.generate");
    for (const char* s : {"${host.protoc}\n", "--plugin=protoc-gen-go=${host.protoc-gen-go}\n", "--go_out=${out}/api\n", "--go_opt=paths=source_relative\n"}) {
        EXPECT_NE(gen.find(s), std::string::npos) << s << "\n" << gen;
    }
    const auto* g = job(r, "protobuf.generate");
    ASSERT_TRUE(g);
    EXPECT_EQ(g->outputs, (std::vector<std::string>{"api/api.pb.go"}));
    // The go.build job builds with api/api.pb.go added to svc/api through -overlay.
    const std::string build = command(r, "go.build");
    EXPECT_NE(build.find("--overlay=api/api.pb.go="), std::string::npos) << build;
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/svc/bin/svc")}).value_or("(failed)"), "jolt\n");
}

// The Go module in a subdirectory of the task: rule.protobuf.go's module
// comes from go.module, as rule.go.executable's does, and package, which
// is resolved against it, places the generated files below the module
// (PROTO-002 rule 1).
TEST_F(ProtobufGoTest, PROTO002_S03_TheGoModuleInASubdirectoryOfTheTask) {
    for (const char* f : {"svc/go.mod", "svc/go.sum", "svc/main.go"}) {
        const std::string text = ReadFile(Join(ws, f));
        Remove(Join(ws, f));
        write(std::string("svc/go/") + (f + 4), text);
    }
    write("svc/jolt.build", "task svc {\n  go.module = \"go\"\n  pb = use rule.protobuf.go {\n    protos  = [\"api/api.proto\"]\n    package = \"go/api\"\n  }\n"
                            "  use rule.go.executable { sources = pb.sources }\n}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // pb.sources holds api/api.pb.go, its path below the module svc/go.
    const auto* g = job(r, "protobuf.generate");
    ASSERT_TRUE(g);
    EXPECT_EQ(g->outputs, (std::vector<std::string>{"api/api.pb.go"}));
    EXPECT_NE(command(r, "protobuf.generate").find("--go_out=${out}/api\n"), std::string::npos) << command(r, "protobuf.generate");
    // The go.build job builds the module svc/go, with api/api.pb.go added
    // to svc/go/api through -overlay.
    const auto* b = job(r, "go.build");
    ASSERT_TRUE(b);
    auto module = b->fields.find("module");
    ASSERT_NE(module, b->fields.end());
    EXPECT_EQ(jolt::dsl::Value(module->second).text, "svc/go");
    EXPECT_NE(command(r, "go.build").find("--overlay=api/api.pb.go="), std::string::npos) << command(r, "go.build");
    // The program, named after the package's directory svc/go (GO-001).
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/svc/bin/go")}).value_or("(failed)"), "jolt\n");

    // A package outside the module is an evaluation error naming the task,
    // the package and the module.
    write("svc/jolt.build", "task svc {\n  go.module = \"go\"\n  pb = use rule.protobuf.go {\n    protos  = [\"api/api.proto\"]\n    package = \"api\"\n  }\n"
                            "  use rule.go.executable { sources = pb.sources }\n}\n");
    r = run({"svc"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"svc/jolt.build:", "the task \"svc\"", "the package \"svc/api\"", "the module \"svc/go\""}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(ProtobufGoTest, PROTO002_S02_GrpcServicesAreGeneratedWithGrpcTrue) {
    if (!OnPath("protoc-gen-go-grpc")) GTEST_SKIP() << "no protoc-gen-go-grpc on PATH: gRPC services aren't tested (PROTO-002)";
    write("svc/jolt.build", "task svc {\n  pb = use rule.protobuf.go {\n    protos  = [\"api/api.proto\"]\n    package = \"api\"\n    grpc    = true\n  }\n"
                            "  use rule.go.executable { sources = pb.sources }\n}\n");
    write("svc/api/api.proto", "syntax = \"proto3\";\npackage api;\noption go_package = \"example.com/svc/api\";\nmessage Hello { string name = 1; }\n"
                               "service Greeter { rpc Say(Hello) returns (Hello); }\n");
    auto r = run({"svc"});
    // protoc also runs protoc-gen-go-grpc, and pb.sources holds
    // api/api_grpc.pb.go, which go build reads through -overlay.
    const auto* g = job(r, "protobuf.generate");
    ASSERT_TRUE(g) << errors(r);
    EXPECT_EQ(g->outputs, (std::vector<std::string>{"api/api.pb.go", "api/api_grpc.pb.go"}));
    const std::string gen = command(r, "protobuf.generate");
    for (const char* s : {"--plugin=protoc-gen-go-grpc=${host.protoc-gen-go-grpc}\n", "--go-grpc_out=${out}/api\n"}) EXPECT_NE(gen.find(s), std::string::npos) << s << "\n" << gen;
    const JobInfo* ran = ranJob(r, "protobuf.generate");
    ASSERT_TRUE(ran) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r);
    EXPECT_NE(command(r, "go.build").find("--overlay=api/api_grpc.pb.go="), std::string::npos);
    // The module's go.mod doesn't require google.golang.org/grpc, so the
    // generated code doesn't build, with go build's error (PROTO-002 rule 4).
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE((errors(r) + printed).find("google.golang.org/grpc"), std::string::npos) << errors(r) << printed;
}

// With grpc, <name>_grpc.pb.go only for a .proto file that declares a
// service: protoc-gen-go-grpc writes none for types.proto, and the job,
// which declares none for it, succeeds (PROTO-002 rule 2).
TEST_F(ProtobufGoTest, PROTO002_S04_WithGrpcOnlyAProtoThatDeclaresAServiceHasAGrpcPbGo) {
    if (!OnPath("protoc-gen-go-grpc")) GTEST_SKIP() << "no protoc-gen-go-grpc on PATH: gRPC services aren't tested (PROTO-002)";
    write("svc/jolt.build", "task svc {\n  pb = use rule.protobuf.go {\n    protos  = [\"api/types.proto\", \"api/api.proto\"]\n    package = \"api\"\n"
                            "    grpc    = true\n  }\n  use rule.go.executable { sources = pb.sources }\n}\n");
    write("svc/api/types.proto", "syntax = \"proto3\";\npackage api;\noption go_package = \"example.com/svc/api\";\nmessage Person { string name = 1; }\n");
    write("svc/api/api.proto", "syntax = \"proto3\";\npackage api;\noption go_package = \"example.com/svc/api\";\nimport \"types.proto\";\n"
                               "message Hello { Person person = 1; }\nservice Greeter { rpc Say(Hello) returns (Hello); }\n");
    auto r = run({"svc"});
    const auto* g = job(r, "protobuf.generate");
    ASSERT_TRUE(g) << errors(r);
    EXPECT_EQ(g->outputs, (std::vector<std::string>{"api/types.pb.go", "api/api.pb.go", "api/api_grpc.pb.go"}));
    const JobInfo* ran = ranJob(r, "protobuf.generate");
    ASSERT_TRUE(ran) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r) << printed;
    const std::string build = command(r, "go.build");
    for (const char* s : {"--overlay=api/types.pb.go=", "--overlay=api/api.pb.go=", "--overlay=api/api_grpc.pb.go="}) {
        EXPECT_NE(build.find(s), std::string::npos) << s << "\n" << build;
    }
    EXPECT_EQ(build.find("types_grpc.pb.go"), std::string::npos) << build;
}

// ---- PROTO-003: Rust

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

// The program of PROTO-003's Background: it includes the generated api.rs
// and round-trips a message through prost. Its build script records what
// it sees of JOLT_GENERATED_DIR: the directory, and whether a generated
// file there opens for writing.
const char* rustMain = R"(mod api {
    include!(concat!(env!("JOLT_GENERATED_DIR"), "/api.rs"));
}
include!(concat!(env!("OUT_DIR"), "/probe.rs"));

use prost::Message;

fn main() {
    let b = api::Hello { name: "jolt".into() }.encode_to_vec();
    println!("{}", api::Hello::decode(&b[..]).unwrap().name);
    println!("{}", GENERATED);
    println!("{}", WRITABLE);
}
)";

// Whether the generated file is writable, asked with access(2) rather than
// by opening it for writing, which would break a sandbox rule (SANDBOX-001
// rules 6 and 17).
const char* rustBuildScript = R"(extern "C" {
    fn access(path: *const std::os::raw::c_char, mode: std::os::raw::c_int) -> std::os::raw::c_int;
}

fn main() {
    let dir = std::env::var("JOLT_GENERATED_DIR").unwrap();
    let path = std::ffi::CString::new(format!("{}/api.rs", dir)).unwrap();
    let writable = unsafe { access(path.as_ptr(), 2) } == 0;
    let out = std::env::var("OUT_DIR").unwrap();
    std::fs::write(format!("{}/probe.rs", out), format!("const GENERATED: &str = {:?};\nconst WRITABLE: bool = {};\n", dir, writable)).unwrap();
}
)";

class ProtobufRustTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    std::map<std::string, std::string> served;  // by path; others are 404

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"protoc", "protoc-gen-prost", "rustc", "cargo"}) {
            if (!OnPath(p)) GTEST_SKIP() << "no " << p << " on PATH: rule.protobuf.rust isn't tested (PROTO-003)";
        }
        const std::string prost(gopp::os::Getenv("JOLT_TEST_RUST_PROST").view());
        if (prost.empty() || !Exists(Join(prost, "Cargo.lock"))) {
            GTEST_SKIP() << "no JOLT_TEST_RUST_PROST, the crates of the Rust protobuf runtime prost (shell.nix): rule.protobuf.rust isn't tested "
                            "(PROTO-003)";
        }
        // The registry, which serves the crates that Cargo.lock locks,
        // <name>-<version>.crate, at /crates/<name>/<name>-<version>.crate.
        for (const auto& file : ReadDirNames(Join(prost, "crates"))) {
            std::size_t dash = std::string::npos;
            for (std::size_t k = 0; k + 1 < file.size(); ++k) {
                if (file[k] == '-' && file[k + 1] >= '0' && file[k + 1] <= '9') dash = k;
            }
            if (dash == std::string::npos) continue;
            served["/crates/" + file.substr(0, dash) + "/" + file] = ReadFile(Join(prost, "crates", file));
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
                    "protobufrust-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        // PROTO-003's Background: tool/Cargo.lock locks prost.
        write("tool/jolt.build", recipe(false));
        write("tool/Cargo.toml", ReadFile(Join(prost, "Cargo.toml")));
        write("tool/Cargo.lock", ReadFile(Join(prost, "Cargo.lock")));
        write("tool/build.rs", rustBuildScript);
        write("tool/src/main.rs", rustMain);
        write("tool/proto/api.proto", "syntax = \"proto3\";\npackage api;\nmessage Hello { string name = 1; }\n");
    }
    void TearDown() override {
        if (server) server->Close();
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
    }
    // generated is a list of at most one directory (RUST-001).
    static std::string recipe(bool grpc) {
        return std::format("task tool {{\n  pb = use rule.protobuf.rust {{\n    protos = [\"proto/api.proto\"]\n{}  }}\n"
                           "  use rule.rust.executable {{ generated = [pb.dir] }}\n}}\n",
                           grpc ? "    grpc   = true\n" : "");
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
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static std::string command(const jolt::dsl::DeclaredJob& j) {
        std::string out;
        for (const auto& a : j.run) out += plain(a) + "\n";
        return out;
    }
    static const JobInfo* ranJob(const SessionResult& r, const std::string& part) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(part) != std::string::npos) return &j;
        }
        return nullptr;
    }
    // A file the local cache holds whose path ends in suffix, as text.
    std::string cached(const std::string& suffix) const {
        for (const auto& rel : WalkTree(Join(cache, "artifacts"))) {
            if (rel.ends_with(suffix) && IsRegular(Join(cache, "artifacts", rel))) return ReadFile(Join(cache, "artifacts", rel));
        }
        return {};
    }
};

}  // namespace

TEST_F(ProtobufRustTest, PROTO003_S01_GeneratedRustIsIncludedByTheCrate) {
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // One protobuf.generate job runs protoc --prost_out with protoc-gen-prost.
    auto gen = jobs(r, "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    const std::string cmd = command(*gen[0]);
    for (const char* s : {"${host.protoc}\n", "--plugin=protoc-gen-prost=${host.protoc-gen-prost}\n", "--prost_out=${out}/rust\n"}) {
        EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    }
    EXPECT_EQ(cmd.find("tonic"), std::string::npos) << cmd;
    EXPECT_EQ(gen[0]->outputs, std::vector<std::string>{"rust/"});
    // The rust.build job reads pb.dir, the generated directory, as an
    // input produced by the protobuf.generate job, which it names to the
    // helper for JOLT_GENERATED_DIR.
    auto build = jobs(r, "rust.build");
    ASSERT_EQ(build.size(), 1u);
    EXPECT_TRUE(std::any_of(build[0]->inputs.begin(), build[0]->inputs.end(),
                            [&](const jolt::dsl::Value& v) { return v.text == "rust/" && v.producer == gen[0]->id; }));
    EXPECT_NE(command(*build[0]).find("--generated=rust/\n"), std::string::npos) << command(*build[0]);
    // The binary builds: it included api.rs from JOLT_GENERATED_DIR, the
    // staged directory, which the job can't write to.
    const std::string out = jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/tool/bin/tool")}).value_or("(failed)");
    ASSERT_TRUE(out.starts_with("jolt\n")) << out;
    std::string dir = out.substr(5, out.find('\n', 5) - 5);
    EXPECT_TRUE(dir.ends_with("/rust")) << dir;
    EXPECT_EQ(dir.find(ws), std::string::npos) << dir;
    EXPECT_TRUE(out.ends_with("\nfalse\n")) << out;
    EXPECT_NE(cached("rust/api.rs").find("pub struct Hello"), std::string::npos);
}

// The generated files count in the rust.build job's fingerprint: built
// again, nothing runs; with another .proto, both jobs run again and the
// crate sees the new field (PROTO-003 rule 3, IDENT-INV-001).
TEST_F(ProtobufRustTest, PROTO003_TheGeneratedFilesCountInTheBuildsFingerprint) {
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranJob(r, "protobuf.generate")) << printed;
    EXPECT_FALSE(ranJob(r, "rust.build")) << printed;
    write("tool/proto/api.proto", "syntax = \"proto3\";\npackage api;\nmessage Hello { string name = 1; int32 id = 2; }\n");
    std::string program = rustMain;
    const std::string field = "name: \"jolt\".into()";
    program.replace(program.find(field), field.size(), field + ", id: 7");
    write("tool/src/main.rs", program);
    r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "protobuf.generate")) << printed;
    EXPECT_TRUE(ranJob(r, "rust.build")) << printed;
    EXPECT_TRUE(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/tool/bin/tool")}).value_or("").starts_with("jolt\n"));
}

TEST_F(ProtobufRustTest, PROTO003_S02_GrpcServicesAreGeneratedWithGrpcTrue) {
    if (!OnPath("protoc-gen-tonic")) GTEST_SKIP() << "no protoc-gen-tonic on PATH: gRPC services aren't tested (PROTO-003)";
    write("tool/jolt.build", recipe(true));
    write("tool/proto/api.proto", "syntax = \"proto3\";\npackage api;\nmessage Hello { string name = 1; }\nservice Greeter { rpc Say(Hello) returns (Hello); }\n");
    auto r = run({"tool"});
    // protoc also runs protoc-gen-tonic, into the same directory.
    auto gen = jobs(r, "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u) << errors(r);
    const std::string cmd = command(*gen[0]);
    for (const char* s : {"--plugin=protoc-gen-prost=${host.protoc-gen-prost}\n", "--plugin=protoc-gen-tonic=${host.protoc-gen-tonic}\n", "--tonic_out=${out}/rust\n"}) {
        EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    }
    const JobInfo* ran = ranJob(r, "protobuf.generate");
    ASSERT_TRUE(ran) << printed;
    EXPECT_EQ(ran->state, State::succeeded) << errors(r);
    // The generated directory holds the service code, which api.rs includes.
    EXPECT_NE(cached("rust/api.rs").find("include!(\"api.tonic.rs\");"), std::string::npos);
    const std::string services = cached("rust/api.tonic.rs");
    EXPECT_NE(services.find("pub mod greeter_client"), std::string::npos) << services;
    EXPECT_NE(services.find("pub mod greeter_server"), std::string::npos) << services;
    // Cargo.lock doesn't lock tonic, so the generated code doesn't build,
    // with cargo's error (PROTO-003 rule 4).
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE((errors(r) + printed).find("tonic"), std::string::npos) << errors(r) << printed;
}
