// End-to-end tests of rule.protobuf.cxx and rule.protobuf.go (PROTO-001,
// PROTO-002): protoc and its plugins generate code that rule.cxx.library
// compiles and a program links against static protobuf and gRPC
// libraries, and Go that go build reads through -overlay with the Go
// protobuf runtime from a module proxy implemented in the test program.
// nix-shell provides protoc, its plugins, the libraries (through
// PKG_CONFIG_PATH) and the runtime's source (shell.nix); without one of
// them, the tests that need it skip with a message naming it.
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
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto gen = jobs(r, "api@linux-amd64-gcc", "protobuf.generate");
    ASSERT_EQ(gen.size(), 1u);
    // Its fingerprint doesn't include grpc_cpp_plugin, and a machine without it can run it.
    EXPECT_EQ(std::find(gen[0]->hosts.begin(), gen[0]->hosts.end(), "grpc_cpp_plugin"), gen[0]->hosts.end());
    EXPECT_EQ(command(*gen[0]).find("grpc"), std::string::npos);
}

TEST_F(ProtobufTest, PROTO001_S03_ProtocFromATaskInsteadOfTheMachine) {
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
