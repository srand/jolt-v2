// The primitive flatbuffers.generate of rule.flatbuffers.cxx,
// rule.flatbuffers.go and rule.flatbuffers.rust (FLATBUF-001): its command,
// inputs and outputs, its checks, the services it reads from a schema, and
// its failure's messages.
#include "flatbuffers/primitives.hpp"

#include <gtest/gtest.h>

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

cxx::FieldValues fields(const std::string& language, std::vector<std::string> schemas) {
    return {{"language", Value::String(language)}, {"schemas", paths(std::move(schemas))}, {"flatc", program("host.flatc")}};
}

// A context whose workspace files are files, by path, with their text.
cxx::Context context(std::map<std::string, std::string> files = {}) {
    cxx::Context ctx;
    ctx.task_name = "msg";
    ctx.task_dir = "msg";
    ctx.files_below = [files](const std::string&) {
        std::vector<std::string> out;
        for (const auto& [p, _] : files) out.push_back(p);
        return out;
    };
    ctx.read_file = [files](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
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

std::vector<std::string> inputs(const cxx::Command& c) {
    std::vector<std::string> out;
    for (const auto& in : c.inputs) out.push_back(in.text);
    return out;
}

cxx::Command translate(const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    auto r = flatbuffers::Translate(f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

const char* monster = "namespace msg;\ntable Monster { name: string; }\nrpc_service Greeter { Say(Monster): Monster; }\n";

}  // namespace

TEST(FLATBUF001, S01_OneJobRunsFlatcCppForAllSchemas) {
    auto c = translate(fields("cpp", {"msg/monster.fbs", "msg/b/more.fbs"}));
    EXPECT_EQ(command(c), "${host.flatc} --cpp -o ${out}/cpp -I msg -I msg/b msg/monster.fbs msg/b/more.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h", "cpp/more_generated.h"}));
}

TEST(FLATBUF001, FlagsComeAfterJoltsOwnOptions) {
    auto f = fields("cpp", {"msg/monster.fbs"});
    f["flags"] = Value::List({Value::String("--gen-object-api"), Value::String("--scoped-enums")});
    EXPECT_EQ(command(translate(f)), "${host.flatc} --cpp -o ${out}/cpp -I msg --gen-object-api --scoped-enums msg/monster.fbs");
    EXPECT_EQ(command(translate(fields("cpp", {"msg/monster.fbs"}))).find("--gen-object-api"), std::string::npos);
}

TEST(FLATBUF001, S04_GrpcAddsTheServiceFilesOfASchemaThatDeclaresOne) {
    auto f = fields("cpp", {"msg/monster.fbs", "msg/plain.fbs"});
    f["grpc"] = Value::Bool(true);
    auto c = translate(f, context({{"msg/monster.fbs", monster}, {"msg/plain.fbs", "namespace msg;\ntable P { x: int; }\n"}}));
    EXPECT_EQ(command(c), "${host.flatc} --cpp --grpc -o ${out}/cpp -I msg msg/monster.fbs msg/plain.fbs");
    // plain.fbs declares no rpc_service: flatc writes no gRPC files for it.
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h", "cpp/monster.grpc.fb.cc", "cpp/monster.grpc.fb.h",
                                                   "cpp/plain_generated.h"}));
}

// With grpc, for C++ and Go, a schema a job produces is an error naming the
// schema and the param grpc: its rpc_service declarations can't be read
// when the task is evaluated (FLATBUF-001 rule 6).
TEST(FLATBUF001, S07_WithGrpcASchemaTheTaskGeneratesIsAnError) {
    for (const char* language : {"cpp", "go"}) {
        auto f = fields(language, {});
        f["schemas"] = Value::List({Value::Generated("job1", "monster.fbs")});
        if (std::string(language) == "go") f["package"] = Value::Path("msg/msg");
        EXPECT_FALSE(flatbuffers::Check(f, "msg", "msg")) << language;  // not without grpc
        f["grpc"] = Value::Bool(true);
        auto e = flatbuffers::Check(f, "msg", "msg", [](const std::string& n) { return "flatbuffers." + n; });
        ASSERT_TRUE(e) << language;
        EXPECT_EQ(e->field, "grpc");
        EXPECT_NE(e->message.find("the task \"msg\" sets flatbuffers.grpc = true, but the schema \"monster.fbs\" is a file a job produces"),
                  std::string::npos)
            << e->message;
        auto r = flatbuffers::Translate(f, context());
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << language;
    }
    // Rust reads no rpc_service declarations: flatc writes no gRPC code for it.
    auto f = fields("rust", {});
    f["schemas"] = Value::List({Value::Generated("job1", "monster.fbs")});
    f["grpc"] = Value::Bool(true);
    EXPECT_FALSE(flatbuffers::Check(f, "msg", "msg"));
}

// The namespace a schema declares, as flatc reads it.
TEST(FLATBUF001, TheNamespaceOfASchemaIsItsLastNamespaceDeclaration) {
    EXPECT_EQ(flatbuffers::Namespace("namespace game.data;\ntable T { x: int; }\n"), "game.data");
    EXPECT_EQ(flatbuffers::Namespace("// namespace a;\ninclude \"b.fbs\";\nnamespace  game . msg ;\n"), "game.msg");
    EXPECT_EQ(flatbuffers::Namespace("namespace a;\ntable T { x: int; }\nnamespace b.c;\n"), "b.c");
    EXPECT_EQ(flatbuffers::Namespace("table T { x: int; }\n"), std::nullopt);
    EXPECT_EQ(flatbuffers::Namespace("attribute \"namespace x;\";\n/* namespace y; */\n"), std::nullopt);
}

// Go code is one file per schema, in the package named after the last
// element of package (FLATBUF-001 rule 8).
TEST(FLATBUF001, S08_GoCodeIsOneFilePerSchemaInThePackageNamedAfterPackage) {
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["package"] = Value::Path("svc/internal/msg");
    cxx::Context ctx = context({{"svc/msg/monster.fbs", monster}});
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(command(c), "${host.flatc} --go --gen-onefile --go-namespace msg -o ${out}/internal/msg -I svc/msg svc/msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"internal/msg/monster_generated.go"}));
}

// With grpc for Go, the last element of the namespace of each schema that
// declares an rpc_service must be the Go package's name (FLATBUF-001 rule
// 8).
TEST(FLATBUF001, S09_WithGrpcASchemaWhoseNamespaceDoesntMatchTheGoPackageIsAnError) {
    std::map<std::string, std::string> files = {{"svc/msg/monster.fbs", "namespace game.data;\ntable Monster { x: int; }\n"
                                                                         "rpc_service Greeter { Say(Monster): Monster; }\n"},
                                                {"svc/msg/plain.fbs", "namespace game.msg;\ntable P { x: int; }\n"
                                                                       "rpc_service Greeter { Say(P): P; }\n"}};
    auto read = [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    auto names = [](const std::string& n) { return "flatbuffers." + n; };
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["package"] = Value::Path("svc/msg");
    EXPECT_FALSE(flatbuffers::Check(f, "svc", "svc", names, read));  // not without grpc
    f["grpc"] = Value::Bool(true);
    auto e = flatbuffers::Check(f, "svc", "svc", names, read);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "package");
    EXPECT_EQ(e->message, "the task \"svc\" sets flatbuffers.grpc = true, and the schema \"svc/msg/monster.fbs\" has the namespace \"game.data\", whose "
                          "last element isn't the Go package's name: the generated Go is in the package \"msg\" (flatbuffers.package), and flatc "
                          "names the package of the gRPC code after the last element of the schema's namespace, which must so be \"msg\"");
    // Through Translate too.
    cxx::Context ctx = context(files);
    ctx.task_dir = "svc";
    EXPECT_TRUE(std::holds_alternative<std::string>(flatbuffers::Translate(f, ctx)));
    // A namespace whose last element is the package's name.
    f["schemas"] = paths({"svc/msg/plain.fbs"});
    EXPECT_FALSE(flatbuffers::Check(f, "svc", "svc", names, read));
    // C++ has no such rule.
    auto cpp = fields("cpp", {"svc/msg/monster.fbs"});
    cpp["grpc"] = Value::Bool(true);
    EXPECT_FALSE(flatbuffers::Check(cpp, "svc", "svc", names, read));
}

// With grpc for Go, a schema that declares no rpc_service has no gRPC code,
// and its namespace isn't checked (FLATBUF-001 rule 8).
TEST(FLATBUF001, S10_WithGrpcASchemaWithoutAnRpcServiceIsntChecked) {
    std::map<std::string, std::string> files = {{"svc/msg/types.fbs", "namespace game.data;\ntable T { x: int; }\n"},
                                                {"svc/msg/bare.fbs", "table B { x: int; }\n"},
                                                {"svc/msg/monster.fbs", monster}};
    auto read = [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    auto f = fields("go", {"svc/msg/types.fbs", "svc/msg/bare.fbs", "svc/msg/monster.fbs"});
    f["package"] = Value::Path("svc/msg");
    f["grpc"] = Value::Bool(true);
    EXPECT_FALSE(flatbuffers::Check(f, "svc", "svc", {}, read));
    cxx::Context ctx = context(files);
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"msg/types_generated.go", "msg/bare_generated.go", "msg/monster_generated.go", "msg/Greeter_grpc.go"}));
}

// With --go-namespace in flags, a gRPC schema's namespace is checked
// against that name rather than package's (FLATBUF-001 rule 8).
TEST(FLATBUF001, S11_WithGoNamespaceInFlagsTheNamespaceIsCheckedAgainstThatName) {
    std::map<std::string, std::string> files = {{"svc/msg/monster.fbs", "namespace game.data;\ntable Monster { x: int; }\n"
                                                                         "rpc_service Greeter { Say(Monster): Monster; }\n"}};
    auto read = [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    auto names = [](const std::string& n) { return "flatbuffers." + n; };
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["package"] = Value::Path("svc/msg");
    f["grpc"] = Value::Bool(true);
    f["flags"] = Value::List({Value::String("--go-namespace"), Value::String("data")});
    EXPECT_FALSE(flatbuffers::Check(f, "svc", "svc", names, read));
    cxx::Context ctx = context(files);
    ctx.task_dir = "svc";
    EXPECT_EQ(command(translate(f, ctx)),
              "${host.flatc} --go --grpc --gen-onefile --go-namespace msg -o ${out}/msg -I svc/msg --go-namespace data svc/msg/monster.fbs");
    f["flags"] = Value::List({Value::String("--go-namespace=other")});
    auto e = flatbuffers::Check(f, "svc", "svc", names, read);
    ASSERT_TRUE(e);
    EXPECT_NE(e->message.find("in the package \"other\""), std::string::npos) << e->message;
    // Without it, the last element of package.
    f.erase("flags");
    EXPECT_TRUE(flatbuffers::Check(f, "svc", "svc", names, read));
}

// With grpc for Go, a schema that declares an rpc_service and no namespace
// is an error naming the schema (FLATBUF-001 rule 8).
TEST(FLATBUF001, S12_AGrpcSchemaWithoutANamespaceIsAnError) {
    std::map<std::string, std::string> files = {{"svc/msg/monster.fbs", "table N { x: int; }\nrpc_service Greeter { Say(N): N; }\n"}};
    auto read = [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["package"] = Value::Path("svc/msg");
    f["grpc"] = Value::Bool(true);
    auto e = flatbuffers::Check(f, "svc", "svc", [](const std::string& n) { return "flatbuffers." + n; }, read);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "package");
    EXPECT_NE(e->message.find("the schema \"svc/msg/monster.fbs\" declares no namespace"), std::string::npos) << e->message;
    EXPECT_NE(e->message.find("in the package \"msg\""), std::string::npos) << e->message;
}

TEST(FLATBUF001, TheServicesOfASchemaAreItsRpcServiceDeclarations) {
    EXPECT_EQ(flatbuffers::Services(monster), std::vector<std::string>{"Greeter"});
    EXPECT_EQ(flatbuffers::Services("// rpc_service A { }\n/* rpc_service B { } */\nattribute \"rpc_service C\";\nrpc_service\n  D {}\n"
                                    "rpc_service E{}\nnamespace rpc_service_x;\n"),
              (std::vector<std::string>{"D", "E"}));
    EXPECT_TRUE(flatbuffers::Services("table T { rpc_service: int; }").empty());
}

TEST(FLATBUF001, S06_IncludePathsAndTheDependenciesSchemasAreInputs) {
    auto f = fields("cpp", {"msg/monster.fbs"});
    f["include_paths"] = paths({"msg", "fbs"});
    f["dep_schemas"] = paths({"fbs/common/vec.fbs"});
    // The .fbs files below its include paths, which its schemas may include.
    auto c = translate(f, context({{"msg/monster.fbs", ""}, {"msg/old.fbs", ""}, {"msg/notes.txt", ""}}));
    EXPECT_EQ(command(c), "${host.flatc} --cpp -o ${out}/cpp -I msg -I fbs msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"cpp/", "cpp/monster_generated.h"}));
    EXPECT_EQ(inputs(c), (std::vector<std::string>{"msg/monster.fbs", "fbs/common/vec.fbs", "msg/old.fbs"}));
}

TEST(FLATBUF001, AnIncludePathAtTheWorkspaceRoot) {
    auto c = translate(fields("cpp", {"monster.fbs"}));
    EXPECT_EQ(command(c), "${host.flatc} --cpp -o ${out}/cpp -I  monster.fbs");
}

TEST(FLATBUF001, EmptySchemasIsAnErrorNamingTheTask) {
    auto e = flatbuffers::Check(fields("cpp", {}), "msg", "msg");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "schemas");
    EXPECT_NE(e->message.find("the task \"msg\""), std::string::npos) << e->message;
}

TEST(FLATBUF001, S02_FlatcRunsGoIntoThePackageOneFilePerSchema) {
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["package"] = Value::Path("svc/msg");
    cxx::Context ctx = context({{"svc/msg/monster.fbs", monster}});
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(command(c), "${host.flatc} --go --gen-onefile --go-namespace msg -o ${out}/msg -I svc/msg svc/msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"msg/monster_generated.go"}));
    // With grpc, a file per rpc_service.
    f["grpc"] = Value::Bool(true);
    c = translate(f, ctx);
    EXPECT_EQ(command(c), "${host.flatc} --go --grpc --gen-onefile --go-namespace msg -o ${out}/msg -I svc/msg svc/msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"msg/monster_generated.go", "msg/Greeter_grpc.go"}));
}

// rule.flatbuffers.go's module, the directory that holds go.mod, places
// the generated files: their paths below it are package's path relative to
// it (FLATBUF-001 rule 2, PROTO-002).
TEST(FLATBUF001, S14_ThePackagesPathRelativeToTheModulePlacesTheGeneratedFiles) {
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["module"] = Value::Path("svc/go");
    f["package"] = Value::Path("svc/go/msg");
    cxx::Context ctx = context({{"svc/msg/monster.fbs", monster}});
    ctx.task_dir = "svc";
    auto c = translate(f, ctx);
    EXPECT_EQ(command(c), "${host.flatc} --go --gen-onefile --go-namespace msg -o ${out}/msg -I svc/msg svc/msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"msg/monster_generated.go"}));
    // A package outside the module is an error naming the task, the
    // package and the module.
    f["package"] = Value::Path("svc/msg");
    auto e = flatbuffers::Check(f, "svc", "svc");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "package");
    EXPECT_NE(e->message.find("the package \"svc/msg\" isn't the module \"svc/go\""), std::string::npos) << e->message;
}

// Of the files below the include paths, only those in the task's directory
// are inputs: an include path outside it reaches only the dependencies'
// schemas (FLATBUF-001 rule 3).
TEST(FLATBUF001, AWideIncludePathReachesOnlyTheTasksOwnFiles) {
    auto f = fields("cpp", {"msg/monster.fbs"});
    f["include_paths"] = paths({""});
    f["dep_schemas"] = paths({"common/vec.fbs"});
    auto c = translate(f, context({{"msg/monster.fbs", ""}, {"msg/old.fbs", ""}, {"common/vec.fbs", ""}, {"other/secret.fbs", ""}}));
    EXPECT_EQ(inputs(c), (std::vector<std::string>{"msg/monster.fbs", "common/vec.fbs", "msg/old.fbs"}));
}

TEST(FLATBUF001, AGoPackageOutsideTheTasksDirectoryIsAnError) {
    auto f = fields("go", {"svc/msg/monster.fbs"});
    f["package"] = Value::Path("other/msg");
    auto e = flatbuffers::Check(f, "svc", "svc");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "package");
    f.erase("package");
    e = flatbuffers::Check(f, "svc", "svc");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "package");
}

TEST(FLATBUF001, S03_FlatcRunsRustIntoOneDirectory) {
    auto c = translate(fields("rust", {"tool/msg/monster.fbs"}));
    EXPECT_EQ(command(c), "${host.flatc} --rust -o ${out}/rust -I tool/msg tool/msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"rust/"}));
    // With grpc, flatc runs with --grpc (it writes no gRPC code for Rust).
    auto f = fields("rust", {"tool/msg/monster.fbs"});
    f["grpc"] = Value::Bool(true);
    c = translate(f);
    EXPECT_EQ(command(c), "${host.flatc} --rust --grpc -o ${out}/rust -I tool/msg tool/msg/monster.fbs");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"rust/"}));
}

TEST(FLATBUF001, S05_FlatcsMessagesNameTheSchemaByItsWorkspacePath) {
    auto f = fields("cpp", {"msg/monster.fbs"});
    f["dep_schemas"] = paths({"fbs/common/vec.fbs"});
    EXPECT_EQ(flatbuffers::Failure(f, 1, "\nerror:\n  /home/u/ws/msg/monster.fbs:3: 30: error: expecting: ; instead got: hp\n\n", "/home/u/ws"),
              "flatc exited with code 1:\nerror:\n  msg/monster.fbs:3: 30: error: expecting: ; instead got: hp");
    // A schema by another path to the workspace, as through a symbolic link.
    EXPECT_EQ(flatbuffers::Failure(f, 1, "error:\n  /real/ws/fbs/common/vec.fbs:2: 1: error: x\n", "/home/u/ws"),
              "flatc exited with code 1:\nerror:\n  fbs/common/vec.fbs:2: 1: error: x");
    EXPECT_EQ(flatbuffers::Failure(f, 2, "", "/home/u/ws"), "flatc exited with code 2");
}
