// C++20 named modules (CXX-006): reading scan results in the P1689 format,
// resolving which source provides each import, and the commands of the
// cxx.scan jobs and of the compiles they create.
#include "cxx/modules.hpp"
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;
namespace mod = jolt::cxx::modules;

namespace {

cxx::Context context(std::string toolchain = "gcc") {
    cxx::Context c;
    c.toolchain = std::move(toolchain);
    c.target_os = "linux";
    c.task_dir = "net";
    c.task_name = "net";
    c.config_name = "linux-amd64-" + c.toolchain;
    return c;
}

std::string text(const Value& a) {
    std::string s;
    for (const auto& seg : a.segments) {
        if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
        if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        if (seg.kind == dsl::Segment::Kind::path) s += "<" + (seg.producer.empty() ? "" : seg.producer + ":") + seg.text + ">";
    }
    return s;
}

std::string args(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) s += (s.empty() ? "" : " ") + text(a);
    return s;
}

cxx::FieldValues fields(std::string source = "net/net.cppm", std::string std = "c++20") {
    return {
        {"source", Value::Path(std::move(source))},
        {"language", Value::String("c++")},
        {"std", Value::String(std::move(std))},
        {"optimize", Value::String("debug")},
        {"defines", Value::List({Value::String("X=1")})},
        {"incpaths", Value::List({Value::Path("net/include")})},
        {"flags", Value::List({Value::String("-Wshadow")})},
    };
}

mod::ScanResult parse(const std::string& json) {
    auto r = mod::ParseP1689(json);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<mod::ScanResult>(r);
}

mod::Unit unit(std::string source, std::optional<std::string> provides, std::vector<std::string> imports, bool own = true, std::string task = "net",
               std::string std = "c++20") {
    mod::Unit u;
    u.source = std::move(source);
    u.task = std::move(task);
    u.std = std::move(std);
    u.own = own;
    u.scan.provides = std::move(provides);
    for (auto& i : imports) u.scan.imports.push_back(mod::Import{std::move(i), false});
    return u;
}

}  // namespace

// gcc 16's -fdeps-format=p1689r5 output.
TEST(CXX006, ParsesGccsScanResult) {
    auto r = parse(R"({
"rules": [
{
"primary-output": "net.cppm.o",
"provides": [
{
"logical-name": "net",
"is-interface": true
}
],
"requires": [
{
"logical-name": "net:addr"
}
]
}
],
"version": 0,
"revision": 0
})");
    EXPECT_EQ(r.provides, std::optional<std::string>("net"));
    EXPECT_TRUE(r.interface);
    ASSERT_EQ(r.imports.size(), 1u);
    EXPECT_EQ(r.imports[0].name, "net:addr");
    EXPECT_FALSE(r.imports[0].header_unit);
}

// clang-scan-deps -format=p1689 output, of an implementation unit.
TEST(CXX006, ParsesClangsScanResult) {
    auto r = parse(R"({"revision":0,"rules":[{"primary-output":"socket.cpp.o","requires":[{"logical-name":"net"}]}],"version":1})");
    EXPECT_FALSE(r.provides);
    ASSERT_EQ(r.imports.size(), 1u);
    EXPECT_EQ(r.imports[0].name, "net");
    auto p = parse(R"({"revision":0,"rules":[{"primary-output":"d.o","provides":[{"is-interface":false,"logical-name":"net:detail","source-path":"d.cpp"}]}],"version":1})");
    EXPECT_EQ(p.provides, std::optional<std::string>("net:detail"));
    EXPECT_FALSE(p.interface);
}

TEST(CXX006, ScanResultsThatCantBeReadAreErrors) {
    for (const char* bad : {"", "[]", "{\"rules\": 1}", "{\"rules\": []}", "{\"rules\": [{\"provides\": [{}]}]}",
                            "{\"rules\": [{\"requires\": [{\"logical-name\": 3}]}]}"}) {
        EXPECT_TRUE(std::holds_alternative<std::string>(mod::ParseP1689(bad))) << bad;
    }
}

TEST(CXX006, S09_HeaderUnitsAndTheStdModulesAreUnsupported) {
    EXPECT_EQ(mod::UnsupportedImport(parse(R"({"rules":[{"requires":[{"logical-name":"net"},{"logical-name":"std"}]}]})")), "std");
    EXPECT_EQ(mod::UnsupportedImport(parse(R"({"rules":[{"requires":[{"logical-name":"std.compat"}]}]})")), "std.compat");
    EXPECT_EQ(mod::UnsupportedImport(parse(R"({"rules":[{"requires":[{"logical-name":"vector","lookup-method":"include-angle"}]}]})")), "<vector>");
    EXPECT_EQ(mod::UnsupportedImport(parse(R"({"rules":[{"requires":[{"logical-name":"x.h","lookup-method":"include-quote"}]}]})")), "\"x.h\"");
    EXPECT_EQ(mod::UnsupportedImport(parse(R"({"rules":[{"requires":[{"logical-name":"standard"}]}]})")), std::nullopt);

    EXPECT_EQ(mod::HeaderUnitImport("import <vector>;\nint x;\n"), "<vector>");
    EXPECT_EQ(mod::HeaderUnitImport("module;\nexport module m;\n  export import \"x.h\";\n"), "\"x.h\"");
    EXPECT_EQ(mod::HeaderUnitImport("import net;\n#include <vector>\nint important;\n"), std::nullopt);
    EXPECT_EQ(mod::HeaderUnitImport("int imports <vector>;\n"), std::nullopt);
}

TEST(CXX006, BmisAreNamedAfterTheirModules) {
    EXPECT_EQ(mod::BmiName("net", "gcc"), "net.gcm");
    EXPECT_EQ(mod::BmiName("net:addr", "gcc"), "net-addr.gcm");
    EXPECT_EQ(mod::BmiName("a.b:c", "clang"), "a.b-c.pcm");
}

TEST(CXX006, S01_ImportsResolveToTheirProviders) {
    // net.cppm exports net and imports :addr; socket.cpp implements net;
    // util.cpp imports nothing; main.cpp, of a dependent, imports net.
    std::vector<mod::Unit> units = {unit("net/net.cppm", "net", {"net:addr"}), unit("net/addr.cppm", "net:addr", {}), unit("net/socket.cpp", std::nullopt, {"net"}),
                                    unit("net/util.cpp", std::nullopt, {})};
    auto r = mod::Resolve(units);
    ASSERT_TRUE(std::holds_alternative<std::vector<mod::Compile>>(r)) << std::get<std::string>(r);
    const auto& c = std::get<std::vector<mod::Compile>>(r);
    EXPECT_EQ(c[0].imports, (std::vector<std::size_t>{1}));
    EXPECT_TRUE(c[1].imports.empty());
    EXPECT_EQ(c[2].imports, (std::vector<std::size_t>{0, 1}));  // and through net, its partition
    EXPECT_TRUE(c[3].imports.empty());
    for (const auto& x : c) EXPECT_FALSE(x.error);
}

TEST(CXX006, S02_ADependencysModulesResolveThroughItsUnits) {
    std::vector<mod::Unit> units = {unit("app/main.cpp", std::nullopt, {"net"}, true, "app"), unit("net/net.cppm", "net", {"net:addr"}, false),
                                    unit("net/addr.cppm", "net:addr", {}, false)};
    auto r = mod::Resolve(units);
    ASSERT_TRUE(std::holds_alternative<std::vector<mod::Compile>>(r));
    const auto& c = std::get<std::vector<mod::Compile>>(r);
    EXPECT_EQ(c[0].imports, (std::vector<std::size_t>{1, 2}));
    EXPECT_TRUE(c[1].imports.empty());  // a dependency's own compiles exist already
}

TEST(CXX006, S06_AnUnknownModuleFailsOnlyItsImportersCompile) {
    std::vector<mod::Unit> units = {unit("net/net.cppm", "net", {}), unit("net/util.cpp", std::nullopt, {"missing"})};
    auto r = mod::Resolve(units);
    ASSERT_TRUE(std::holds_alternative<std::vector<mod::Compile>>(r));
    const auto& c = std::get<std::vector<mod::Compile>>(r);
    EXPECT_FALSE(c[0].error);
    ASSERT_TRUE(c[1].error);
    EXPECT_EQ(*c[1].error, "\"net/util.cpp\" of the task \"net\" imports the module \"missing\", which neither the task nor a dependency it sees provides");
}

TEST(CXX006, S07_TwoProvidersFail) {
    auto r = mod::Resolve({unit("net/net.cppm", "net", {}), unit("net/util.cpp", std::nullopt, {"net"}), unit("net/other.cppm", "net", {})});
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the module \"net\" is provided by two sources: \"net/net.cppm\" of the task \"net\" and \"net/other.cppm\" of the task \"net\"");
    // Also one of a dependency's.
    auto d = mod::Resolve({unit("app/net.cppm", "net", {}, true, "app"), unit("net/net.cppm", "net", {}, false)});
    ASSERT_TRUE(std::holds_alternative<std::string>(d));
    EXPECT_NE(std::get<std::string>(d).find("\"net/net.cppm\" of the task \"net\""), std::string::npos);
}

TEST(CXX006, S08_AnImportCycleFails) {
    auto r = mod::Resolve({unit("net/util.cpp", std::nullopt, {"a"}), unit("net/a.cppm", "a", {"b"}), unit("net/b.cppm", "b", {"c"}), unit("net/c.cppm", "c", {"a"})});
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r),
              "an import cycle between modules: \"a\" (net/a.cppm) imports \"b\" (net/b.cppm) imports \"c\" (net/c.cppm) imports \"a\"");
    // A module that imports itself.
    auto self = mod::Resolve({unit("net/a.cppm", "a", {"a"})});
    ASSERT_TRUE(std::holds_alternative<std::string>(self));
    EXPECT_EQ(std::get<std::string>(self), "an import cycle between modules: \"a\" (net/a.cppm) imports \"a\"");
}

TEST(CXX006, S12_ADependencysModuleBuiltWithAnotherStandardFails) {
    auto r = mod::Resolve({unit("app/main.cpp", std::nullopt, {"net"}, true, "app", "c++20"), unit("net/net.cppm", "net", {}, false, "net", "c++23")});
    ASSERT_TRUE(std::holds_alternative<std::vector<mod::Compile>>(r));
    const auto& c = std::get<std::vector<mod::Compile>>(r);
    ASSERT_TRUE(c[0].error);
    EXPECT_EQ(*c[0].error,
              "\"app/main.cpp\" of the task \"app\" imports the module \"net\" of the dependency \"net\", whose modules artifact has cxx.std = \"c++23\", "
              "but \"app/main.cpp\" is compiled with cxx.std = \"c++20\"");
}

TEST(CXX006, TheScanRunsGccsScannerWithTheCompilesSettings) {
    auto r = cxx::Translate("cxx.scan", fields(), context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    EXPECT_EQ(args(c), "${toolchain.cxx} -x c++ -std=c++20 -Og -DX=1 -I<net/include> -fmodules-ts -E -MD -MF ${tmp}/deps.d -MT net.cppm.o "
                       "-fdeps-format=p1689r5 -fdeps-file=${out}/net.cppm.ddi -fdeps-target=net.cppm.o -Wshadow <net/net.cppm> -o ${tmp}/scan.ii");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"net.cppm.ddi"}));
    EXPECT_EQ(c.language, "c++");
    EXPECT_EQ(c.inputs.front(), Value::Path("net/net.cppm"));
}

TEST(CXX006, TheScanRunsClangScanDepsWithTheCompilesCommand) {
    auto r = cxx::Translate("cxx.scan", fields(), context("clang"));
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    EXPECT_EQ(args(std::get<cxx::Command>(r)), "${toolchain.scan_deps} -format=p1689 -o ${out}/net.cppm.ddi -- ${toolchain.cxx} -x c++ -std=c++20 -Og -DX=1 "
                                               "-I<net/include> -Wshadow -c <net/net.cppm> -o net.cppm.o");
}

TEST(CXX006, S10_S11_ModulesNeedCxx20AndGccOrClang) {
    auto msvc = cxx::Translate("cxx.scan", fields(), context("msvc"));
    ASSERT_TRUE(std::holds_alternative<std::string>(msvc));
    EXPECT_EQ(std::get<std::string>(msvc), "the task \"net\" uses C++20 modules (cxx.modules = true), which the toolchain \"msvc\" of the configuration "
                                           "\"linux-amd64-msvc\" doesn't support; use gcc or clang");
    auto old = cxx::Translate("cxx.scan", fields("net/net.cppm", "c++17"), context());
    ASSERT_TRUE(std::holds_alternative<std::string>(old));
    EXPECT_EQ(std::get<std::string>(old), "the task \"net\" uses C++20 modules (cxx.modules = true), which need cxx.std = \"c++20\" or later; its cxx.std is \"c++17\"");
    for (const char* std : {"c++20", "c++23", "c++26"}) EXPECT_TRUE(std::holds_alternative<cxx::Command>(cxx::Translate("cxx.scan", fields("net/net.cppm", std), context()))) << std;
}

TEST(CXX006, GccsModuleCompileReadsAModuleMapper) {
    cxx::ModuleUse use;
    use.provides = "net";
    use.imports.push_back({"net:addr", Value::Generated("net@c/cxx.library#1.compile", "net-addr.gcm")});
    auto r = cxx::ModuleCompile(fields(), context(), use);
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"net.cppm.o", "net.gcm"}));
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, "module.map");
    std::vector<std::string> lines;
    for (const auto& l : c.files[0].second) lines.push_back(text(l));
    EXPECT_EQ(lines, (std::vector<std::string>{"net ${out}/net.gcm", "net:addr <net@c/cxx.library#1.compile:net-addr.gcm>"}));
    std::string a = args(c);
    EXPECT_NE(a.find("-fmodules-ts -fmodule-mapper=${tmp}/module.map -gno-record-gcc-switches -Wshadow -c <net/net.cppm> -o ${out}/net.cppm.o"), std::string::npos) << a;
    EXPECT_NE(a.find("-MD -MF ${tmp}/deps.d -ffile-prefix-map="), std::string::npos) << a;
}

TEST(CXX006, ClangsModuleCompileNamesItsBmis) {
    cxx::ModuleUse use;
    use.provides = "net";
    use.imports.push_back({"net:addr", Value::Generated("p", "net-addr.pcm")});
    auto r = cxx::ModuleCompile(fields(), context("clang"), use);
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    EXPECT_TRUE(c.files.empty());
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"net.cppm.o", "net.pcm"}));
    std::string a = args(c);
    EXPECT_NE(a.find("${toolchain.cxx} -x c++-module -std=c++20"), std::string::npos) << a;
    EXPECT_NE(a.find("-fmodules-embed-all-files -fmodule-output=${out}/net.pcm -fmodule-file=net:addr=<p:net-addr.pcm> -Wshadow -c"), std::string::npos) << a;
    // An implementation unit is compiled as C++ and writes no BMI.
    cxx::ModuleUse impl;
    impl.imports.push_back({"net", Value::Generated("q", "net.pcm")});
    auto ri = cxx::ModuleCompile(fields("net/socket.cpp"), context("clang"), impl);
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(ri));
    EXPECT_EQ(std::get<cxx::Command>(ri).outputs, (std::vector<std::string>{"socket.cpp.o"}));
    EXPECT_NE(args(std::get<cxx::Command>(ri)).find("-x c++ -std=c++20"), std::string::npos);
}
