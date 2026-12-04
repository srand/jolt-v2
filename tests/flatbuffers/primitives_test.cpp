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

TEST(FLATBUF001, WithGrpcAGeneratedSchemaIsAnError) {
    auto f = fields("cpp", {});
    f["schemas"] = Value::List({Value::Generated("job1", "gen/monster.fbs")});
    EXPECT_TRUE(std::holds_alternative<cxx::Command>(flatbuffers::Translate(f, context())));  // not without grpc
    f["grpc"] = Value::Bool(true);
    auto r = flatbuffers::Translate(f, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("\"gen/monster.fbs\" is a generated file"), std::string::npos) << std::get<std::string>(r);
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
