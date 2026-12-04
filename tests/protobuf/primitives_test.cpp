// The primitive protobuf.generate of rule.protobuf.cxx, rule.protobuf.go and
// rule.protobuf.rust (PROTO-001, PROTO-002, PROTO-003): its command, inputs and outputs, its checks, and
// its failure's messages.
#include "protobuf/primitives.hpp"

#include <gtest/gtest.h>

#include <format>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

using namespace jolt;
using dsl::Segment;
using dsl::Value;

namespace {

Value program(const std::string& placeholder) {
    Value v = Value::String("");
    v.segments.push_back(Segment{Segment::Kind::placeholder, placeholder});
    return v;
}

Value paths(std::vector<std::string> ps) {
    std::vector<Value> items;
    for (auto& p : ps) items.push_back(Value::Path(std::move(p)));
    return Value::List(std::move(items));
}

cxx::FieldValues cpp(std::vector<std::string> protos) {
    return {{"language", Value::String("cpp")}, {"protos", paths(std::move(protos))}, {"protoc", program("host.protoc")},
            {"grpc_plugin", program("host.grpc_cpp_plugin")}};
}

// A .proto file that declares a service, and one that declares none.
const char* serviceProto = "syntax = \"proto3\";\npackage api;\nmessage Req {}\nservice Greeter {\n  rpc Hi(Req) returns (Req);\n}\n";
const char* messageProto = "syntax = \"proto3\";\npackage api;\nmessage Person { string name = 1; }\n";

cxx::Context context(std::vector<std::string> files = {}, std::map<std::string, std::string> texts = {}) {
    cxx::Context ctx;
    ctx.task_name = "api";
    ctx.task_dir = "api";
    ctx.files_below = [files](const std::string&) { return files; };
    ctx.read_file = [texts](const std::string& p) -> std::optional<std::string> {
        auto it = texts.find(p);
        if (it == texts.end()) return std::nullopt;
        return it->second;
    };
    return ctx;
}

std::string text(const Value& v) {
    std::string s;
    for (const auto& seg : v.segments) s += seg.kind == Segment::Kind::placeholder ? "${" + seg.text + "}" : seg.text;
    return s;
}

std::string command(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) s += (s.empty() ? "" : " ") + text(a);
    return s;
}

cxx::Command translate(const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    auto r = protobuf::Translate(f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

}  // namespace

TEST(PROTO001, S01_OneJobRunsProtocCppOutForAllProtos) {
    auto c = translate(cpp({"api/api.proto", "api/b/more.proto"}));
    EXPECT_EQ(command(c), "${host.protoc} -Iapi -Iapi/b --cpp_out=${out}/cpp api/api.proto api/b/more.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/api.pb.cc", "cpp/api.pb.h", "cpp/b/more.pb.cc", "cpp/b/more.pb.h"}));
}

TEST(PROTO001, S02_GrpcRunsGrpcCppPluginWithGrpcOut) {
    auto f = cpp({"api/api.proto"});
    f["grpc"] = Value::Bool(true);
    auto c = translate(f, context({}, {{"api/api.proto", serviceProto}}));
    EXPECT_EQ(command(c), "${host.protoc} -Iapi --cpp_out=${out}/cpp --plugin=protoc-gen-grpc=${host.grpc_cpp_plugin} --grpc_out=${out}/cpp api/api.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/api.pb.cc", "cpp/api.pb.h", "cpp/api.grpc.pb.cc", "cpp/api.grpc.pb.h"}));
}

// With grpc, the gRPC files only of the .proto files that declare a
// service, as their text gives them: grpc_cpp_plugin's files for one
// without are empty, and aren't outputs (PROTO-001 rule 4).
TEST(PROTO001, S10_WithGrpcOnlyAProtoThatDeclaresAServiceHasGrpcFiles) {
    auto f = cpp({"api/types.proto", "api/api.proto"});
    f["grpc"] = Value::Bool(true);
    auto c = translate(f, context({}, {{"api/types.proto", messageProto}, {"api/api.proto", serviceProto}}));
    EXPECT_EQ(command(c), "${host.protoc} -Iapi --cpp_out=${out}/cpp --plugin=protoc-gen-grpc=${host.grpc_cpp_plugin} --grpc_out=${out}/cpp "
                          "api/types.proto api/api.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/types.pb.cc", "cpp/types.pb.h", "cpp/api.pb.cc", "cpp/api.pb.h", "cpp/api.grpc.pb.cc",
                                                   "cpp/api.grpc.pb.h"}));
}

// With grpc, a .proto file a job produces, the task's own or a
// dependency's, is an error naming it and the param grpc: its services
// can't be read when the task is evaluated. Without grpc, or for Rust,
// whose output is a directory, it isn't (PROTO-001 rule 4, PROTO-002
// rule 2).
TEST(PROTO001, S11_GrpcWithAProtoAJobProducesIsAnError) {
    for (const char* language : {"cpp", "go"}) {
        SCOPED_TRACE(language);
        cxx::FieldValues f = {{"language", Value::String(language)}, {"protos", Value::List({Value::Generated("gen", "api.proto")})},
                              {"import_paths", Value::List({Value::Generated("gen", "")})}, {"protoc", program("host.protoc")},
                              {"plugin", program("host.protoc-gen-go")}, {"package", Value::Path("api")}};
        EXPECT_FALSE(protobuf::Check(f, "api", "api"));
        f["grpc"] = Value::Bool(true);
        auto e = protobuf::Check(f, "api", "api", [](const std::string& n) { return n + " (protobuf." + n + ")"; });
        ASSERT_TRUE(e);
        EXPECT_EQ(e->field, "grpc");
        for (const char* s : {"the task \"api\"", "grpc (protobuf.grpc) = true", "the .proto file \"api.proto\"", "a file a job produces"}) {
            EXPECT_NE(e->message.find(s), std::string::npos) << s << "\n" << e->message;
        }
        auto r = protobuf::Translate(f, context());
        ASSERT_TRUE(std::holds_alternative<std::string>(r));
        EXPECT_NE(std::get<std::string>(r).find("a file a job produces"), std::string::npos);
    }
    cxx::FieldValues rust = {{"language", Value::String("rust")}, {"protos", Value::List({Value::Generated("gen", "api.proto")})},
                             {"import_paths", Value::List({Value::Generated("gen", "")})}, {"protoc", program("host.protoc")},
                             {"grpc", Value::Bool(true)}};
    EXPECT_FALSE(protobuf::Check(rust, "api", "api"));
}

// A .proto file's services: its top-level service declarations, not a word
// service in a comment, a string, a field's or an enum value's name, or an
// option.
TEST(PROTO001, TheServicesOfAProtoAreItsTopLevelServiceDeclarations) {
    EXPECT_EQ(protobuf::Services(serviceProto), (std::vector<std::string>{"Greeter"}));
    EXPECT_TRUE(protobuf::Services(messageProto).empty());
    EXPECT_EQ(protobuf::Services("service A {}\nmessage M { string service = 1; }\nservice B{ rpc X(M) returns (M) {} }\n"),
              (std::vector<std::string>{"A", "B"}));
    EXPECT_TRUE(protobuf::Services("// service A {}\n/* service B {} */\noption (x) = 'service C {';\nmessage M { string s = 1 [json_name = \"service D {\"]; }\n"
                                   "enum E { service = 0; }\n")
                    .empty());
}

TEST(PROTO001, WithoutGrpcThePluginIsntRun) {
    EXPECT_EQ(command(translate(cpp({"api/api.proto"}))).find("grpc"), std::string::npos);
}

TEST(PROTO001, S05_ImportPathsAndTheDependenciesProtoFilesAreInputs) {
    auto f = cpp({"api/api.proto"});
    f["import_paths"] = paths({"api", ""});
    f["dep_protos"] = paths({"common/types.proto"});
    // The .proto files below its import paths, which it may import.
    auto c = translate(f, context({"api/api.proto", "api/old.proto", "api/notes.txt"}));
    EXPECT_EQ(command(c), "${host.protoc} -Iapi -I --cpp_out=${out}/cpp api/api.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/api.pb.cc", "cpp/api.pb.h"}));
    std::vector<std::string> inputs;
    for (const auto& in : c.inputs) inputs.push_back(in.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"api/api.proto", "common/types.proto", "api/old.proto"}));
}

// Of the files below the import paths, only those in the task's directory
// are inputs: a wide import path, as the workspace root of
// import_paths = [".."] in api/, reaches only the dependencies' .proto
// files (PROTO-001 rule 3).
TEST(PROTO001, S09_AWideImportPathReachesOnlyTheTasksOwnFiles) {
    auto f = cpp({"api/api.proto"});
    f["import_paths"] = paths({""});
    f["dep_protos"] = paths({"dep/dep.proto"});
    auto c = translate(f, context({"api/api.proto", "api/sub/more.proto", "common/types.proto", "dep/dep.proto", "dep/unpublished.proto", "apix/x.proto"}));
    std::vector<std::string> inputs;
    for (const auto& in : c.inputs) inputs.push_back(in.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"api/api.proto", "dep/dep.proto", "api/sub/more.proto"}));
    // A task at the workspace root reads every file below its import paths.
    cxx::Context root = context({"api/api.proto", "common/types.proto"});
    root.task_dir = ".";
    c = translate(f, root);
    inputs.clear();
    for (const auto& in : c.inputs) inputs.push_back(in.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"api/api.proto", "dep/dep.proto", "common/types.proto"}));
}

TEST(PROTO001, AProtoIsNamedByItsPathBelowTheFirstImportPathThatHoldsIt) {
    std::vector<Value> ips = {Value::Path("api/sub"), Value::Path("")};
    EXPECT_EQ(protobuf::VirtualPath(Value::Path("api/sub/x.proto"), ips), "x.proto");
    EXPECT_EQ(protobuf::VirtualPath(Value::Path("api/y.proto"), ips), "api/y.proto");
    EXPECT_EQ(protobuf::VirtualPath(Value::Path("api/y.proto"), {Value::Path("lib")}), std::nullopt);
}

TEST(PROTO001, EmptyProtosIsAnErrorNamingTheTask) {
    auto e = protobuf::Check(cpp({}), "api", "api");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "protos");
    EXPECT_NE(e->message.find("the task \"api\""), std::string::npos) << e->message;
}

TEST(PROTO001, AProtoBelowNoImportPathIsAnError) {
    auto f = cpp({"api/api.proto"});
    f["import_paths"] = paths({"lib"});
    auto e = protobuf::Check(f, "api", "api");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "import_paths");
    EXPECT_NE(e->message.find("\"api/api.proto\" isn't below any of the import paths \"lib\""), std::string::npos) << e->message;
}

TEST(PROTO001, S04_ProtocsMessagesNameTheProtoByItsWorkspacePath) {
    std::string e = protobuf::Failure(cpp({"api/api.proto"}), 1, "api.proto:3:31: Expected field number.\n");
    EXPECT_EQ(e, "protoc exited with code 1:\napi/api.proto:3:31: Expected field number.");
    EXPECT_EQ(protobuf::Failure(cpp({"api/api.proto"}), 2, ""), "protoc exited with code 2");
}

TEST(PROTO002, S01_ProtocRunsGoOutThroughProtocGenGoIntoThePackage) {
    cxx::FieldValues f = {{"language", Value::String("go")},
                          {"protos", paths({"svc/api/api.proto"})},
                          {"protoc", program("host.protoc")},
                          {"plugin", program("host.protoc-gen-go")},
                          {"grpc_plugin", program("host.protoc-gen-go-grpc")},
                          {"package", Value::Path("svc/api")}};
    cxx::Context ctx = context();
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(command(c), "${host.protoc} -Isvc/api --plugin=protoc-gen-go=${host.protoc-gen-go} --go_out=${out}/api --go_opt=paths=source_relative "
                          "svc/api/api.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"api/api.pb.go"}));
    f["grpc"] = Value::Bool(true);
    ctx.read_file = [](const std::string& p) -> std::optional<std::string> {
        if (p == "svc/api/api.proto") return std::string(serviceProto);
        return std::nullopt;
    };
    c = translate(f, ctx);
    EXPECT_NE(command(c).find("--plugin=protoc-gen-go-grpc=${host.protoc-gen-go-grpc} --go-grpc_out=${out}/api --go-grpc_opt=paths=source_relative"),
              std::string::npos)
        << command(c);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"api/api.pb.go", "api/api_grpc.pb.go"}));
}

// With grpc, <name>_grpc.pb.go only for a .proto file that declares a
// service: protoc-gen-go-grpc writes none for one without (PROTO-002
// rule 2).
TEST(PROTO002, S04_WithGrpcOnlyAProtoThatDeclaresAServiceHasAGrpcPbGo) {
    cxx::FieldValues f = {{"language", Value::String("go")},
                          {"protos", paths({"svc/api/types.proto", "svc/api/api.proto"})},
                          {"protoc", program("host.protoc")},
                          {"plugin", program("host.protoc-gen-go")},
                          {"grpc_plugin", program("host.protoc-gen-go-grpc")},
                          {"grpc", Value::Bool(true)},
                          {"package", Value::Path("svc/api")}};
    cxx::Context ctx = context({}, {{"svc/api/types.proto", messageProto}, {"svc/api/api.proto", serviceProto}});
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"api/types.pb.go", "api/api.pb.go", "api/api_grpc.pb.go"}));
    EXPECT_NE(command(c).find("--go-grpc_out=${out}/api"), std::string::npos) << command(c);
}

TEST(PROTO002, APackageOutsideTheTasksDirectoryIsAnError) {
    cxx::FieldValues f = {{"language", Value::String("go")}, {"protos", paths({"svc/api/api.proto"})}, {"protoc", program("host.protoc")},
                          {"plugin", program("host.protoc-gen-go")}, {"package", Value::Path("other/api")}};
    auto e = protobuf::Check(f, "svc", "svc");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "package");
}

// The Go module in a subdirectory of the task: package is resolved against
// module, and the generated files' paths below the module are its path
// relative to module (PROTO-002 rule 1).
TEST(PROTO002, S03_ThePackagesPathRelativeToTheModulePlacesTheGeneratedFiles) {
    cxx::FieldValues f = {{"language", Value::String("go")},
                          {"protos", paths({"svc/api/api.proto"})},
                          {"protoc", program("host.protoc")},
                          {"plugin", program("host.protoc-gen-go")},
                          {"module", Value::Path("svc/go")},
                          {"package", Value::Path("svc/go/api")}};
    cxx::Context ctx = context();
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(command(c), "${host.protoc} -Isvc/api --plugin=protoc-gen-go=${host.protoc-gen-go} --go_out=${out}/api --go_opt=paths=source_relative "
                          "svc/api/api.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"api/api.pb.go"}));
    // package is the module itself: the files are at the module's top.
    f["package"] = Value::Path("svc/go");
    c = translate(f, ctx);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"api.pb.go"}));
    // A package that isn't the module or below it is an error naming the
    // task, the package and the module; the task's directory, which isn't
    // the module, doesn't count.
    for (const char* pkg : {"svc/api", "svc", "other/go/api", "svc/gox"}) {
        f["package"] = Value::Path(pkg);
        auto e = protobuf::Check(f, "svc", "svc", [](const std::string& n) { return "protobuf." + n; });
        ASSERT_TRUE(e) << pkg;
        EXPECT_EQ(e->field, "package");
        EXPECT_EQ(e->message, std::format("the task \"svc\": the package \"{}\" isn't the module \"svc/go\" or a directory below it (protobuf.package)", pkg));
    }
    // The module at the workspace root holds every package.
    f["module"] = Value::Path(".");
    f["package"] = Value::Path("svc/go/api");
    EXPECT_EQ(translate(f, ctx).outputs, (std::vector<std::string>{"svc/go/api/api.pb.go"}));
}

namespace {

cxx::FieldValues rust(std::vector<std::string> protos) {
    return {{"language", Value::String("rust")},
            {"protos", paths(std::move(protos))},
            {"protoc", program("host.protoc")},
            {"plugin", program("host.protoc-gen-prost")},
            {"grpc_plugin", program("host.protoc-gen-tonic")}};
}

}  // namespace

// protoc --prost_out through protoc-gen-prost into the directory rust/,
// where prost names a file per protobuf package; that directory is the
// output, since the packages are in the .proto files (PROTO-003 rules 1, 2).
TEST(PROTO003, S01_ProtocRunsProstOutThroughProtocGenProstIntoOneDirectory) {
    auto c = translate(rust({"tool/proto/api.proto"}));
    EXPECT_EQ(command(c), "${host.protoc} -Itool/proto --plugin=protoc-gen-prost=${host.protoc-gen-prost} --prost_out=${out}/rust "
                          "--prost_opt=flat_output_dir tool/proto/api.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"rust/"}));
    EXPECT_EQ(command(c).find("tonic"), std::string::npos);
}

TEST(PROTO003, S02_WithGrpcProtocAlsoRunsProtocGenTonicIntoTheSameDirectory) {
    auto f = rust({"tool/proto/api.proto", "tool/proto/more.proto"});
    f["grpc"] = Value::Bool(true);
    auto c = translate(f);
    EXPECT_EQ(command(c), "${host.protoc} -Itool/proto --plugin=protoc-gen-prost=${host.protoc-gen-prost} --prost_out=${out}/rust "
                          "--prost_opt=flat_output_dir --plugin=protoc-gen-tonic=${host.protoc-gen-tonic} --tonic_out=${out}/rust "
                          "--tonic_opt=flat_output_dir tool/proto/api.proto tool/proto/more.proto");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"rust/"}));
}

TEST(PROTO003, AJobForRustNeedsItsPlugins) {
    auto f = rust({"api/api.proto"});
    f.erase("plugin");
    auto r = protobuf::Translate(f, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("\"plugin\""), std::string::npos);
    f = rust({"api/api.proto"});
    f.erase("grpc_plugin");
    EXPECT_TRUE(std::holds_alternative<cxx::Command>(protobuf::Translate(f, context())));  // not without grpc
    f["grpc"] = Value::Bool(true);
    r = protobuf::Translate(f, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("\"grpc_plugin\""), std::string::npos);
}

// The .proto files it may import are its inputs, as for C++ (PROTO-001
// rule 3, PROTO-003 rule 1).
TEST(PROTO003, TheProtoFilesBelowTheImportPathsAreInputs) {
    auto c = translate(rust({"api/api.proto"}), context({"api/api.proto", "api/common.proto", "api/README.md"}));
    std::vector<std::string> inputs;
    for (const auto& in : c.inputs) inputs.push_back(in.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"api/api.proto", "api/common.proto"}));
}
