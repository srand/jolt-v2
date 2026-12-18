// Tests of toolchain definitions in *.rules files and the toolchains that
// configurations name (DSL-023, DSL-005).
#include "dsl/config.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"

#include <gtest/gtest.h>

#include <format>
#include <memory>

using namespace jolt::dsl;

namespace {

// The definitions of rules files, by path and text, resolved.
std::variant<Toolchains, Error> resolve(const std::vector<std::pair<std::string, std::string>>& files) {
    std::vector<ToolchainDef> defs;
    for (const auto& [path, text] : files) {
        auto r = Parse(SourceFile{path, text, FileKind::rules});
        if (r.error) return *r.error;
        auto rf = CollectRules(std::make_shared<const File>(std::move(*r.file)));
        if (auto* e = std::get_if<Error>(&rf)) return *e;
        for (auto& d : std::get<RuleFile>(rf).toolchains) defs.push_back(std::move(d));
    }
    return ResolveToolchains(defs);
}

std::variant<Toolchains, Error> resolve(const std::string& text) { return resolve({{"rules/toolchains.rules", text}}); }

Toolchains ok(const std::variant<Toolchains, Error>& r) {
    if (auto* e = std::get_if<Error>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<Toolchains>(r);
}

std::string err(const std::variant<Toolchains, Error>& r) {
    if (!std::holds_alternative<Error>(r)) {
        ADD_FAILURE() << "expected an error";
        return {};
    }
    return std::get<Error>(r).String();
}

const char* background = R"(toolchain gcc13 : gcc { version = "13" }
toolchain go123 : go { version = "1.23" }
toolchain poky : gcc { task = poky_sdk }
)";

using ConfigMap = std::map<std::string, Config>;

std::variant<ConfigMap, Error> configs(const std::string& text, const Toolchains& t) {
    auto r = Parse(SourceFile{"jolt.workspace", text, FileKind::workspace});
    if (r.error) return *r.error;
    return LoadConfigs(*r.file, t);
}

}  // namespace

TEST(DSL023, TheBuiltinToolchains) {
    const auto& b = BuiltinToolchains();
    ASSERT_EQ(b.size(), 11u);
    for (const char* k : {"gcc", "clang", "msvc", "go", "rust", "zig", "python", "perl", "java", "dotnet", "node"}) {
        ASSERT_TRUE(b.contains(k)) << k;
        EXPECT_EQ(b.at(k).kind, k);
        EXPECT_TRUE(b.at(k).version.empty());
    }
    EXPECT_EQ(b.at("gcc").Language(), "C/C++");
    EXPECT_EQ(b.at("msvc").Language(), "C/C++");
    EXPECT_EQ(b.at("go").Language(), "go");
    EXPECT_EQ(b.at("rust").Language(), "rust");  // RUST-001
    EXPECT_EQ(b.at("node").Language(), "node");  // NODE-001
    EXPECT_TRUE(b.at("rust").target.empty());
    EXPECT_EQ(b.at("zig").Language(), "zig");  // ZIG-001
    EXPECT_TRUE(b.at("zig").target.empty());
    EXPECT_EQ(b.at("perl").Language(), "perl");  // PERL-001
    EXPECT_EQ(b.at("dotnet").Language(), "dotnet");  // DOTNET-001
    EXPECT_EQ(b.at("java").Language(), "java");  // JAVA-001
}

// DOTNET-001 rules 1 and 5: a dotnet toolchain sets version, packages (a
// list of <id>/<version>), target_framework, source and lock (relative to
// its rules file), which a toolchain based on it inherits; a configuration
// names at most one.
TEST(DOTNET001, ADotnetToolchainSetsPackagesTargetFrameworkSourceAndLock) {
    auto t = ok(resolve("toolchain net8 : dotnet {\n  version          = \"8\"\n  target_framework = \"net8.0\"\n"
                        "  packages         = [\"Serilog.Sinks.Console/6.0.0\"]\n  lock             = \"nuget.lock\"\n"
                        "  source           = \"https://nuget.example.com/v3/index.json\"\n}\n"
                        "toolchain net8b : net8 { }\n"
                        "toolchain plain : dotnet { version = \"8\" }\n"));
    EXPECT_EQ(t.at("net8").kind, "dotnet");
    EXPECT_EQ(t.at("net8").version, "8");
    EXPECT_EQ(t.at("net8").nuget_packages, (std::vector<std::string>{"Serilog.Sinks.Console/6.0.0"}));
    EXPECT_EQ(t.at("net8").target_framework, "net8.0");
    EXPECT_EQ(t.at("net8").lock, "rules/nuget.lock");
    EXPECT_EQ(t.at("net8").lock_at.file, "rules/toolchains.rules");
    EXPECT_EQ(t.at("net8").source, "https://nuget.example.com/v3/index.json");
    EXPECT_EQ(t.at("net8b").lock, "rules/nuget.lock");
    EXPECT_TRUE(t.at("plain").nuget_packages.empty());
    auto c = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"net8\"]\n}\n", t);
    ASSERT_TRUE((std::holds_alternative<std::map<std::string, Config>>(c))) << std::get<Error>(c).String();
    ASSERT_NE(std::get<ConfigMap>(c).at("linux-amd64").DotnetToolchain(), nullptr);
    EXPECT_EQ(std::get<ConfigMap>(c).at("linux-amd64").DotnetToolchain()->name, "net8");
    auto two = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"dotnet\", \"net8\"]\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<Error>(two));
    EXPECT_NE(std::get<Error>(two).String().find("names two dotnet toolchains"), std::string::npos) << std::get<Error>(two).String();
}

// DOTNET-001 rule 5, DOTNET-001-S08: each mistake of a dotnet toolchain's
// settings is an evaluation error naming the definition, the entry or
// setting and its location.
TEST(DOTNET001, S08_ADotnetToolchainsSettingsAreChecked) {
    const std::string head = "toolchain net8 : dotnet {\n  target_framework = \"net8.0\"\n  lock             = \"nuget.lock\"\n";
    auto failsWith = [&](const std::string& text, std::vector<std::string> wanted) {
        std::string e = err(resolve(text));
        for (const auto& w : wanted) EXPECT_NE(e.find(w), std::string::npos) << w << " in: " << e;
    };
    failsWith(head + "  packages         = [\"Serilog/4.*\"]\n}\n", {"rules/toolchains.rules:4:", "\"net8\"", "\"Serilog/4.*\""});
    failsWith(head + "  packages         = [\"Serilog/[4.0,5.0)\"]\n}\n", {"\"net8\"", "Serilog/[4.0,5.0)"});
    failsWith(head + "  packages         = [\"Serilog\"]\n}\n", {"\"Serilog\""});
    failsWith(head + "  packages         = [\"Serilog/4.0.0\", \"serilog/4.1.0\"]\n}\n", {"two packages", "serilog/4.1.0"});
    failsWith("toolchain net8 : dotnet {\n  target_framework = \"net8.0\"\n  packages = [\"A/1.0.0\"]\n}\n", {"\"net8\"", "without lock"});
    failsWith("toolchain net8 : dotnet {\n  lock = \"nuget.lock\"\n  packages = [\"A/1.0.0\"]\n}\n", {"\"net8\"", "without target_framework"});
    failsWith("toolchain net8 : dotnet {\n  lock = \"nuget.lock\"\n}\n", {"rules/toolchains.rules:2:", "lock without packages"});
    failsWith("toolchain net8 : dotnet {\n  lock = \"../../nuget.lock\"\n  packages = [\"A/1.0.0\"]\n  target_framework = \"net8.0\"\n}\n",
              {"outside the workspace"});
    failsWith("toolchain net8 : dotnet {\n  target_framework = \"net48\"\n}\n", {"rules/toolchains.rules:2:", "\"net48\""});
    failsWith("toolchain net8 : dotnet {\n  source = \"http://nuget.example.com/v3/index.json\"\n}\n",
              {"rules/toolchains.rules:2:", "http://nuget.example.com/v3/index.json", "https"});
    failsWith("toolchain net8 : dotnet {\n  packages = \"packages.txt\"\n}\n", {"doesn't apply to a dotnet toolchain"});
    failsWith("toolchain net8 : dotnet {\n  task    = sdk\n  version = \"8\"\n}\n", {"\"net8\""});
    for (const char* k : {"gcc", "go", "python", "perl"}) {
        std::string e = err(resolve(std::string("toolchain x : ") + k + " { target_framework = \"net8.0\" }\n"));
        EXPECT_NE(e.find("sets target_framework, which doesn't apply"), std::string::npos) << k << ": " << e;
    }
}

// PERL-001 rules 1 and 4, DSL-023 rule 2: a perl toolchain sets version,
// modules (relative to its rules file) and task, which a toolchain based on
// it inherits; a configuration names at most one, and one that names none
// uses the builtin perl.
TEST(PERL001, APerlToolchainSetsVersionModulesAndTask) {
    auto t = ok(resolve("toolchain perl538 : perl {\n  version = \"5.38\"\n  modules = \"cpan.lock\"\n}\n"
                        "toolchain perlmine : perl538 { }\n"
                        "toolchain perlbuilt : perl { task = perl.build }\n"));
    EXPECT_EQ(t.at("perl538").kind, "perl");
    EXPECT_EQ(t.at("perl538").version, "5.38");
    EXPECT_EQ(t.at("perl538").modules, "rules/cpan.lock");
    EXPECT_EQ(t.at("perl538").modules_file, "rules/toolchains.rules");
    EXPECT_EQ(t.at("perl538").modules_pos.line, 3);
    EXPECT_EQ(t.at("perlmine").modules, "rules/cpan.lock");
    EXPECT_EQ(t.at("perlbuilt").task, "perl.build");
    auto c = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"perl538\"]\n}\n"
                     "config plain {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n",
                     t);
    ASSERT_TRUE((std::holds_alternative<std::map<std::string, Config>>(c))) << std::get<Error>(c).String();
    const auto& cs = std::get<std::map<std::string, Config>>(c);
    ASSERT_NE(cs.at("linux-amd64").PerlToolchain(), nullptr);
    EXPECT_EQ(cs.at("linux-amd64").PerlToolchainOrBuiltin().name, "perl538");
    EXPECT_EQ(cs.at("linux-amd64").CxxToolchain()->name, "gcc");
    EXPECT_EQ(cs.at("plain").PerlToolchain(), nullptr);
    EXPECT_EQ(cs.at("plain").PerlToolchainOrBuiltin().name, "perl");
    auto two = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"perl\", \"perl538\"]\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<Error>(two));
    EXPECT_NE(std::get<Error>(two).String().find("names two perl toolchains"), std::string::npos) << std::get<Error>(two).String();
}

// DSL-023 rules 2 and 5: modules only for perl, and perl sets no drivers,
// target or packages; task together with version is an error.
TEST(PERL001, APerlToolchainThatSetsDriversTargetOrPackagesIsAnError) {
    for (const char* s : {"cc = \"/usr/bin/gcc\"", "cxx = \"/usr/bin/g++\"", "cl = \"cl.exe\"", "target = \"x\"", "packages = \"req.txt\""}) {
        std::string e = err(resolve(std::string("toolchain p : perl { ") + s + " }\n"));
        EXPECT_NE(e.find("doesn't apply to a perl toolchain; a perl toolchain sets version, modules or task"), std::string::npos) << s << ": " << e;
    }
    for (const char* k : {"gcc", "go", "python"}) {
        std::string e = err(resolve(std::string("toolchain x : ") + k + " { modules = \"cpan.lock\" }\n"));
        EXPECT_NE(e.find("sets modules, which doesn't apply"), std::string::npos) << k << ": " << e;
    }
    std::string e = err(resolve("toolchain p : perl {\n  task    = perl.build\n  version = \"5.38\"\n}\n"));
    EXPECT_NE(e.find("\"p\""), std::string::npos) << e;
    e = err(resolve("toolchain p : perl { modules = \"../../cpan.lock\" }\n"));
    EXPECT_NE(e.find("the modules file \"../../cpan.lock\" of the toolchain \"p\" lies outside the workspace"), std::string::npos) << e;
}

// ZIG-001 rule 2: a zig toolchain may set version and target, a Zig target
// triple, which a toolchain based on it inherits; a configuration names at
// most one zig toolchain, beside the others.
TEST(ZIG001, AZigToolchainSetsVersionAndATargetItsBasesInherit) {
    auto t = ok(resolve("toolchain zig014 : zig { version = \"0.14\" }\n"
                        "toolchain zig_mcu : zig014 { target = \"thumb-freestanding-eabi\" }\n"));
    EXPECT_EQ(t.at("zig014").kind, "zig");
    EXPECT_EQ(t.at("zig014").version, "0.14");
    EXPECT_TRUE(t.at("zig014").target.empty());
    EXPECT_EQ(t.at("zig_mcu").target, "thumb-freestanding-eabi");
    EXPECT_EQ(t.at("zig_mcu").version, "0.14");
    EXPECT_EQ(t.at("zig_mcu").Language(), "zig");
    auto c = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\", \"zig014\"]\n}\n", t);
    ASSERT_TRUE((std::holds_alternative<std::map<std::string, Config>>(c))) << std::get<Error>(c).String();
    const Config& cfg = std::get<std::map<std::string, Config>>(c).at("linux-amd64");
    ASSERT_NE(cfg.ZigToolchain(), nullptr);
    EXPECT_EQ(cfg.ZigToolchain()->name, "zig014");
    EXPECT_EQ(cfg.CxxToolchain()->name, "gcc");
    auto two = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"zig\", \"zig014\"]\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<Error>(two));
    EXPECT_NE(std::get<Error>(two).String().find("names two zig toolchains, \"zig\" and \"zig014\""), std::string::npos) << std::get<Error>(two).String();
}

// ZIG-001 rule 2, DSL-023 rule 5: zig isn't a C/C++ toolchain; a zig
// definition that sets cc, cxx, cl or task is an evaluation error.
TEST(ZIG001, AZigToolchainThatSetsDriversOrATaskIsAnError) {
    for (const char* s : {"task = sdk", "cc = \"/usr/bin/gcc\"", "cxx = \"/usr/bin/g++\"", "cl = \"cl.exe\"", "packages = \"req.txt\""}) {
        std::string e = err(resolve(std::string("toolchain z : zig { ") + s + " }\n"));
        EXPECT_NE(e.find("doesn't apply to a zig toolchain; a zig toolchain sets version or target"), std::string::npos) << s << ": " << e;
    }
}

// A rust toolchain may set target, a Rust target triple, which a toolchain
// based on it inherits (DSL-023, RUST-001).
TEST(DSL023, ARustToolchainSetsATargetItsBasesInherit) {
    auto t = ok(resolve("toolchain rust-musl : rust { target = \"x86_64-unknown-linux-musl\" }\n"
                        "toolchain rust-musl-199 : rust-musl { version = \"1.99\" }\n"));
    EXPECT_EQ(t.at("rust-musl").kind, "rust");
    EXPECT_EQ(t.at("rust-musl").target, "x86_64-unknown-linux-musl");
    EXPECT_EQ(t.at("rust-musl-199").target, "x86_64-unknown-linux-musl");
    EXPECT_EQ(t.at("rust-musl-199").version, "1.99");
    EXPECT_EQ(t.at("rust-musl-199").Language(), "rust");
}

// A configuration names at most one rust toolchain, beside a C/C++ and a
// go one (DSL-005).
TEST(DSL023, AConfigurationNamesOneRustToolchainBesideTheOthers) {
    Toolchains tc = ok(resolve("toolchain rust-musl : rust { target = \"x86_64-unknown-linux-musl\" }\n"));
    auto c = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"go\", \"rust-musl\"]\n}\n", tc);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(c)) << std::get<Error>(c).String();
    const Config& cfg = std::get<ConfigMap>(c).at("linux-amd64");
    ASSERT_TRUE(cfg.RustToolchain());
    EXPECT_EQ(cfg.RustToolchain()->name, "rust-musl");
    EXPECT_EQ(cfg.RustToolchain()->target, "x86_64-unknown-linux-musl");
    EXPECT_EQ(cfg.CxxToolchain()->name, "gcc");
    auto two = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"rust\", \"rust-musl\"]\n}\n", tc);
    ASSERT_TRUE(std::holds_alternative<Error>(two));
    EXPECT_NE(std::get<Error>(two).String().find("names two rust toolchains, \"rust\" and \"rust-musl\""), std::string::npos) << std::get<Error>(two).String();
}

TEST(DSL023, DefinitionsAreParsedFormattedAndDumped) {
    std::string text = std::string(background) + "toolchain gcc13x : gcc13 { cxx = \"/opt/gcc-13/bin/g++\" }\n";
    EXPECT_FALSE(CheckFormat(SourceFile{"rules/toolchains.rules", text, FileKind::rules}));
    auto r = Parse(SourceFile{"rules/toolchains.rules", "toolchain gcc13 : gcc { version = \"13\" }\n", FileKind::rules});
    ASSERT_FALSE(r.error) << r.error->String();
    EXPECT_EQ(Dump(*r.file), "(toolchain gcc13 : gcc (= version \"13\"))");
    auto f = Format(SourceFile{"rules/toolchains.rules", "toolchain   gcc13:gcc {\nversion=\"13\"\n}\n", FileKind::rules});
    ASSERT_TRUE(std::holds_alternative<std::string>(f));
    EXPECT_EQ(std::get<std::string>(f), "toolchain gcc13 : gcc {\n  version = \"13\"\n}\n");
}

TEST(DSL023, BackgroundDefinitionsResolve) {
    auto t = ok(resolve(background));
    ASSERT_TRUE(t.contains("gcc13") && t.contains("go123") && t.contains("poky"));
    EXPECT_EQ(t.at("gcc13").kind, "gcc");
    EXPECT_EQ(t.at("gcc13").version, "13");
    EXPECT_EQ(t.at("gcc13").file, "rules/toolchains.rules");
    EXPECT_EQ(t.at("gcc13").pos.line, 1);
    EXPECT_EQ(t.at("go123").kind, "go");
    EXPECT_EQ(t.at("go123").version, "1.23");
    EXPECT_EQ(t.at("poky").kind, "gcc");
    EXPECT_EQ(t.at("poky").task, "poky_sdk");
    EXPECT_TRUE(t.contains("gcc") && t.contains("go"));  // and the builtin ones
}

TEST(DSL023, S04_AToolchainBasedOnAnotherInheritsItsSettings) {
    auto t = ok(resolve(std::string(background) + "toolchain gcc13x : gcc13 { cxx = \"/opt/gcc-13/bin/g++\" }\n"));
    ASSERT_TRUE(t.contains("gcc13x"));
    const Toolchain& x = t.at("gcc13x");
    EXPECT_EQ(x.kind, "gcc");
    EXPECT_EQ(x.version, "13");
    EXPECT_EQ(x.cxx, "/opt/gcc-13/bin/g++");
    EXPECT_TRUE(x.cc.empty());
    // Bases chain, across files and in any order.
    t = ok(resolve({{"rules/a.rules", "toolchain c : b { version = \"14\" }\n"},
                    {"rules/b.rules", "toolchain b : a { cc = \"/opt/bin/gcc\" }\ntoolchain a : clang { cxx = \"/opt/bin/clang++\" }\n"}}));
    EXPECT_EQ(t.at("c").kind, "clang");
    EXPECT_EQ(t.at("c").version, "14");
    EXPECT_EQ(t.at("c").cc, "/opt/bin/gcc");
    EXPECT_EQ(t.at("c").cxx, "/opt/bin/clang++");
    // A setting of its own replaces its base's.
    t = ok(resolve("toolchain a : gcc { version = \"13\" }\ntoolchain b : a { version = \"13.2\" }\n"));
    EXPECT_EQ(t.at("b").version, "13.2");
}

TEST(DSL023, S05_AnUnknownBaseIsAnErrorListingTheToolchains) {
    std::string e = err(resolve("toolchain gcc13 : gcc { version = \"13\" }\n\n# 3\ntoolchain x : gccc { version = \"13\" }\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:4:15: "), std::string::npos) << e;
    EXPECT_NE(e.find("\"x\" is based on \"gccc\""), std::string::npos) << e;
    EXPECT_NE(e.find("the toolchains are \"clang\", \"dotnet\", \"gcc\", \"gcc13\", \"go\", \"java\", \"msvc\", \"node\", \"perl\", \"python\", \"rust\", \"x\" or \"zig\""), std::string::npos) << e;
}

TEST(DSL023, ACycleOfBasesIsAnErrorNamingIt) {
    std::string e = err(resolve("toolchain a : b { version = \"1\" }\ntoolchain b : c { version = \"2\" }\ntoolchain c : a { version = \"3\" }\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("a cycle of toolchains based on each other: \"a\" -> \"b\" -> \"c\" -> \"a\""), std::string::npos) << e;
    e = err(resolve("toolchain a : a { version = \"1\" }\n"));
    EXPECT_NE(e.find("\"a\" -> \"a\""), std::string::npos) << e;
}

TEST(DSL023, ADuplicateOrBuiltinNameIsAnErrorNamingBothLocations) {
    std::string e = err(resolve({{"rules/a.rules", "toolchain x : gcc { version = \"13\" }\n"}, {"rules/b.rules", "\ntoolchain x : gcc { version = \"14\" }\n"}}));
    EXPECT_NE(e.find("rules/b.rules:2:1: the toolchain \"x\" is defined twice: at rules/a.rules line 1 and rules/b.rules line 2"), std::string::npos) << e;
    e = err(resolve("toolchain gcc : clang { version = \"18\" }\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:1:1: the toolchain \"gcc\" is builtin"), std::string::npos) << e;
    e = err(resolve("toolchain go : go { version = \"1.23\" }\n"));
    EXPECT_NE(e.find("the toolchain \"go\" is builtin"), std::string::npos) << e;
}

TEST(DSL023, AnUnknownSettingIsAnError) {
    std::string e = err(resolve("toolchain x : gcc {\n  version = \"13\"\n  ar      = \"/usr/bin/ar\"\n}\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:3:3: the toolchain \"x\" sets \"ar\"; a toolchain definition sets version, cc, cxx, cl, clang_tidy, task, target, packages, modules, artifacts, boms, exclusions, repository, target_framework, source or lock"),
              std::string::npos)
        << e;
    e = err(resolve("toolchain x : gcc {\n  job { run = [] }\n}\n"));
    EXPECT_NE(e.find("a toolchain definition sets version, cc, cxx, cl, clang_tidy, task, target, packages, modules, artifacts, boms, exclusions, repository, target_framework, source or lock"), std::string::npos) << e;
}

TEST(DSL023, ASettingThatDoesntApplyToTheKindIsAnError) {
    for (const char* s : {"task = sdk", "cc = \"/usr/bin/gcc\"", "cxx = \"/usr/bin/g++\"", "cl = \"cl.exe\""}) {
        std::string e = err(resolve(std::string("toolchain g : go { ") + s + " }\n"));
        EXPECT_NE(e.find("doesn't apply to a go toolchain; a go toolchain sets only version"), std::string::npos) << s << ": " << e;
    }
    // task, cc, cxx and cl for rust; target for any kind but rust (RUST-001).
    for (const char* s : {"task = sdk", "cc = \"/usr/bin/gcc\"", "cxx = \"/usr/bin/g++\"", "cl = \"cl.exe\""}) {
        std::string e = err(resolve(std::string("toolchain r : rust { ") + s + " }\n"));
        EXPECT_NE(e.find("doesn't apply to a rust toolchain; a rust toolchain sets version or target"), std::string::npos) << s << ": " << e;
    }
    for (const char* base : {"gcc", "clang", "msvc", "go"}) {
        std::string e = err(resolve(std::string("toolchain t : ") + base + " { target = \"x86_64-unknown-linux-musl\" }\n"));
        EXPECT_NE(e.find(std::string("the toolchain \"t\" sets target, which doesn't apply to a ") + base + " toolchain"), std::string::npos)
            << base << ": " << e;
    }
    std::string e = err(resolve("toolchain m : msvc { cxx = \"cl.exe\" }\n"));
    EXPECT_NE(e.find("the toolchain \"m\" sets cxx, which doesn't apply to a msvc toolchain"), std::string::npos) << e;
    e = err(resolve("toolchain g : gcc { cl = \"cl.exe\" }\n"));
    EXPECT_NE(e.find("the toolchain \"g\" sets cl, which doesn't apply to a gcc toolchain"), std::string::npos) << e;
    // Of the kind of the builtin root, through bases.
    e = err(resolve("toolchain go123 : go { version = \"1.23\" }\ntoolchain g : go123 { cxx = \"/usr/bin/g++\" }\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("doesn't apply to a go toolchain"), std::string::npos) << e;
    ok(resolve("toolchain m : msvc { cl = \"C:/VS/cl.exe\" }\ntoolchain n : msvc { task = sdk }\n"));
}

TEST(DSL023, TaskTogetherWithVersionOrDriversIsAnError) {
    for (const char* s : {"version = \"13\"", "cc = \"/usr/bin/gcc\"", "cxx = \"/usr/bin/g++\""}) {
        std::string e = err(resolve(std::string("toolchain x : gcc {\n  task = sdk\n  ") + s + "\n}\n"));
        EXPECT_NE(e.find("rules/toolchains.rules:3:"), std::string::npos) << s << ": " << e;
        EXPECT_NE(e.find("the toolchain \"x\" has both task and "), std::string::npos) << s << ": " << e;
    }
    // Also with a setting of its base.
    std::string e = err(resolve("toolchain gcc13 : gcc { version = \"13\" }\ntoolchain x : gcc13 { task = sdk }\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("has both task and version, one of them from its base"), std::string::npos) << e;
}

TEST(DSL023, AnEmptyVersionIsAnError) {
    std::string e = err(resolve("toolchain x : gcc { version = \"\" }\n"));
    EXPECT_NE(e.find("rules/toolchains.rules:1:31: the toolchain \"x\" has an empty version"), std::string::npos) << e;
}

TEST(DSL023, ADefinitionNeedsANameAndABase) {
    std::string e = err(resolve("toolchain x { version = \"13\" }\n"));
    EXPECT_NE(e.find("a toolchain definition needs a name and a base: toolchain <name> : <base> { ... }"), std::string::npos) << e;
}

TEST(DSL023, AVersionMatchesAsAPrefixEndingBeforeADot) {
    EXPECT_TRUE(ToolchainVersionMatches("13", "13"));
    EXPECT_TRUE(ToolchainVersionMatches("13", "13.2.0"));
    EXPECT_TRUE(ToolchainVersionMatches("13.2", "13.2.0"));
    EXPECT_FALSE(ToolchainVersionMatches("13", "130.1"));
    EXPECT_FALSE(ToolchainVersionMatches("13", "14.1.0"));
    EXPECT_FALSE(ToolchainVersionMatches("13.2.0", "13.2"));
    EXPECT_TRUE(ToolchainVersionMatches("", "14.1.0"));
}

TEST(DSL005, S07_ConfigurationsNameDefinedToolchainsAtMostOneOfEachLanguage) {
    auto t = ok(resolve(background));
    auto r = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"go123\"]\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << std::get<Error>(r).String();
    const Config& c = std::get<ConfigMap>(r).at("linux-amd64");
    ASSERT_EQ(c.toolchains.size(), 2u);
    ASSERT_TRUE(c.CxxToolchain());
    ASSERT_TRUE(c.GoToolchain());
    EXPECT_EQ(c.CxxToolchain()->name, "gcc13");
    EXPECT_EQ(c.CxxToolchain()->version, "13");
    EXPECT_EQ(c.GoToolchain()->name, "go123");
    EXPECT_EQ(c.attrs.at("toolchain").Plain(), "gcc");  // the C/C++ kind (DSL-013)

    // A go toolchain alone: config.toolchain isn't defined.
    r = configs("config g {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"go\"\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << std::get<Error>(r).String();
    const Config& g = std::get<ConfigMap>(r).at("g");
    EXPECT_FALSE(g.CxxToolchain());
    EXPECT_FALSE(g.attrs.contains("toolchain"));

    r = configs("config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"poky\"]\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).String().find("the configuration \"linux-amd64\" names two C/C++ toolchains, \"gcc13\" and \"poky\""),
              std::string::npos)
        << std::get<Error>(r).String();

    r = configs("config c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", 3]\n}\n", t);
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).String().find("toolchain is the name of a toolchain, or a list of names"), std::string::npos)
        << std::get<Error>(r).String();
}

// DSL-023 rules 2 and 5, CXX-010 rule 9: clang_tidy, the clang-tidy that
// rule.cxx.tidy runs, for gcc and clang; inherited from the base; an error
// for any other kind and together with task.
TEST(DSL023, ClangTidyIsASettingOfGccAndClang) {
    auto t = ok(resolve("toolchain clang19 : clang { clang_tidy = \"/opt/llvm-19/bin/clang-tidy\" }\n"
                        "toolchain clang19d : clang19 { version = \"19\" }\n"
                        "toolchain gcc16 : gcc { clang_tidy = \"/opt/llvm/bin/clang-tidy\" }\n"));
    EXPECT_EQ(t.at("clang19").clang_tidy, "/opt/llvm-19/bin/clang-tidy");
    EXPECT_EQ(t.at("clang19d").clang_tidy, "/opt/llvm-19/bin/clang-tidy");
    EXPECT_EQ(t.at("gcc16").clang_tidy, "/opt/llvm/bin/clang-tidy");
    EXPECT_TRUE(BuiltinToolchains().at("clang").clang_tidy.empty());
    for (const char* kind : {"msvc", "go", "rust", "zig", "python", "perl"}) {
        std::string e = err(resolve(std::format("toolchain x : {} {{ clang_tidy = \"/bin/clang-tidy\" }}\n", kind)));
        EXPECT_NE(e.find("rules/toolchains.rules:1:"), std::string::npos) << e;
        EXPECT_NE(e.find(std::format("the toolchain \"x\" sets clang_tidy, which doesn't apply to a {} toolchain", kind)), std::string::npos) << e;
    }
    std::string e = err(resolve("toolchain sdk : clang {\n  task       = llvm_sdk\n  clang_tidy = \"bin/clang-tidy\"\n}\n"));
    EXPECT_NE(e.find("the toolchain \"sdk\" has both task and clang_tidy"), std::string::npos) << e;
}
