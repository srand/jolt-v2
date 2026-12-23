// jolt inspect (ENGINE-009).
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <regex>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* libBuild = R"(# The network library.
task lib {
  # Build with assertions.
  param debug: bool = false
  param backend: string in ["epoll", "uring"]
  use rule.cxx.library
  requires    = [private zlib]
  cxx.sources = ["a.cpp"]
  cxx.headers = ["x.h"]
}
)";

class InspectTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "inspect-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("lib/jolt.build", libBuild);
        write("lib/x.h", "#pragma once\nint x();\n");
        write("lib/a.cpp", "#include \"x.h\"\nint a() { return 1; }\n");
        write("zlib/jolt.build", "task zlib {\n  use rule.cxx.library\n  cxx.sources = [\"z.cpp\"]\n}\n");
        write("zlib/z.cpp", "int z() { return 0; }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    InspectResult inspect(const std::string& request, InspectLevel level = InspectLevel::debug, std::string salt = {}) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.salt = std::move(salt);
        return InspectTask(o, request, level);
    }
    SessionResult build(const std::string& request, std::string salt = {}) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = {request};
        o.salt = std::move(salt);
        return RunSession(o);
    }
    static std::string errors(const InspectResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const Inspection::Param* param(const Inspection& in, const std::string& name) {
        for (const auto& p : in.params) {
            if (p.name == name) return &p;
        }
        return nullptr;
    }
    static std::map<std::string, std::string> fingerprints(const SessionResult& r, const std::string& instance) {
        std::map<std::string, std::string> out;
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) out[i.jobs[k].outputs.at(0)] = i.fingerprints[k];
        }
        return out;
    }
    static std::map<std::string, std::string> fingerprints(const Inspection& in) {
        std::map<std::string, std::string> out;
        for (const auto& j : in.jobs) out[j.outputs.at(0)] = j.fingerprint.value_or("");
        return out;
    }
    // jolt inspect through the command line, from the workspace.
    std::pair<int, std::string> cli(std::vector<std::string> args) {
        gopp::bytes::Buffer out, err;
        args.insert(args.begin(), "inspect");
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        return {code, out.String().str() + err.String().str()};
    }
};

}  // namespace

TEST_F(InspectTest, ENGINE009_S01_ParametersAllowedValuesAndDocumentation) {
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    const Inspection& in = *r.inspection;
    EXPECT_EQ(in.task, "lib");
    EXPECT_EQ(in.doc, "The network library.");
    EXPECT_EQ(in.file, "lib/jolt.build");
    EXPECT_EQ(in.line, 2);
    const auto* debug = param(in, "debug");
    ASSERT_TRUE(debug);
    EXPECT_EQ(debug->type, "bool");
    EXPECT_EQ(debug->doc, "Build with assertions.");
    ASSERT_TRUE(debug->value);
    EXPECT_EQ(*debug->value, jolt::dsl::Value::Bool(false));
    EXPECT_TRUE(debug->is_default);
    const auto* backend = param(in, "backend");
    ASSERT_TRUE(backend && backend->allowed && backend->value);
    EXPECT_EQ(backend->allowed->items, (std::vector<jolt::dsl::Value>{jolt::dsl::Value::String("epoll"), jolt::dsl::Value::String("uring")}));
    EXPECT_EQ(*backend->value, jolt::dsl::Value::String("epoll"));
    EXPECT_FALSE(backend->is_default);
}

// Documentation is the comment lines without the # and one space after it
// (ENGINE-009 rule 2): a line indented further keeps the rest of its
// indentation, below the first as on it, for a task, a param and a
// definition; an empty line stays empty.
TEST_F(InspectTest, ENGINE009_DocumentationLinesKeepTheirIndentation) {
    write("doc/jolt.build", R"(# Options:
#   fast   skips the checks
#
# The end.
task doc {
  # Which one:
  #   a or b
  param which: string = "a"
}
)");
    write("rules/doc.rules", "# Copies:\n#   one file\nrule doc.copy {\n  # The file:\n  #   a path\n  param src: path\n}\n");
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    auto r = inspect("doc", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(r.inspection->doc, "Options:\n  fast   skips the checks\n\nThe end.");
    auto [code, text] = cli({"doc"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("doc  (doc/jolt.build line 5)\n  Options:\n    fast   skips the checks\n\n  The end.\n"), std::string::npos) << text;
    EXPECT_NE(text.find("\n      Which one:\n        a or b\n"), std::string::npos) << text;
    auto [dcode, dtext] = cli({"rule.doc.copy"});
    ASSERT_EQ(dcode, 0) << dtext;
    EXPECT_NE(dtext.find(")\n  Copies:\n    one file\n"), std::string::npos) << dtext;
    EXPECT_NE(dtext.find("  doc.src: path\n      The file:\n        a path\n"), std::string::npos) << dtext;
}

TEST_F(InspectTest, ENGINE009_S02_AnUnboundParameterWithoutADefault) {
    auto r = inspect("lib", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    EXPECT_EQ(r.inspection->params.size(), 2u);
    EXPECT_EQ(r.inspection->unbound, std::vector<std::string>{"backend"});
    EXPECT_FALSE(r.inspection->has_instance);
    auto [code, text] = cli({"lib"});
    EXPECT_EQ(code, 0);
    EXPECT_NE(text.find("Set backend to show"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S03_DependenciesConfigurationAndRules) {
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection& in = *r.inspection;
    EXPECT_EQ(in.config, "linux-amd64-gcc");
    ASSERT_EQ(in.deps.size(), 1u);
    EXPECT_EQ(in.deps[0].instance, "zlib@linux-amd64-gcc");
    EXPECT_TRUE(in.deps[0].private_);
    EXPECT_EQ(in.rules, std::vector<std::string>{"cxx.library"});
    ASSERT_TRUE(in.artifacts.contains("headers"));
    EXPECT_EQ(in.artifacts.at("headers").at("files").items, std::vector<jolt::dsl::Value>{jolt::dsl::Value::Path("lib/x.h")});
}

TEST_F(InspectTest, ENGINE009_S04_TheDebugLevelShowsJobsFingerprintsAndCacheStatus) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto b = build("lib:backend=epoll");
    ASSERT_EQ(b.exit_code, 0);
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection& in = *r.inspection;
    ASSERT_EQ(in.jobs.size(), 2u);
    EXPECT_EQ(fingerprints(in), fingerprints(b, "lib:backend=epoll@linux-amd64-gcc"));
    for (const auto& j : in.jobs) {
        EXPECT_TRUE(j.cached) << j.name;
        EXPECT_FALSE(j.command.empty()) << j.name;
    }
}

TEST_F(InspectTest, ENGINE009_S05_TheDebugLevelsInfluencesExplainAFingerprint) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    ASSERT_EQ(build("lib:backend=epoll").exit_code, 0);
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection::Job* compile = nullptr;
    const Inspection::Job* archive = nullptr;
    for (const auto& j : r.inspection->jobs) {
        if (j.kind == "cxx.compile") compile = &j;
        if (j.kind == "cxx.archive") archive = &j;
    }
    ASSERT_TRUE(compile && archive && compile->influences && archive->influences);
    ASSERT_EQ(compile->influences->inputs.size(), 1u);
    EXPECT_EQ(compile->influences->inputs[0].path, "lib/a.cpp");
    EXPECT_EQ(compile->influences->candidate_headers, std::vector<std::string>{"lib/x.h"});
    ASSERT_EQ(compile->include_record.size(), 1u);
    EXPECT_EQ(compile->include_record[0].path, "lib/x.h");
    EXPECT_TRUE(compile->base);
    // The archive's input a.cpp.o comes from the compile's fingerprint.
    ASSERT_EQ(archive->influences->generated.size(), 1u);
    EXPECT_EQ(jolt::ident::Hex(archive->influences->generated[0].producer), *compile->fingerprint);
    auto [code, text] = cli({"-vv", "lib:backend=epoll"});
    EXPECT_EQ(code, 0);
    // (The command line uses the default local cache, so only what doesn't
    // depend on this test's cache is checked here.)
    EXPECT_NE(text.find("candidate       lib/x.h"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S06_ACompileThatMustRunBeforeItsFingerprintIsKnown) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    ASSERT_EQ(build("lib:backend=epoll").exit_code, 0);
    write("lib/x.h", "#pragma once\nint x(int);\n");
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& j : r.inspection->jobs) {
        EXPECT_FALSE(j.fingerprint) << j.name;
        EXPECT_FALSE(j.waits_for.empty()) << j.name;
    }
}

TEST_F(InspectTest, ENGINE009_S07_SaltedFingerprints) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto b = build("lib:backend=epoll", "2026-11");
    ASSERT_EQ(b.exit_code, 0);
    auto r = inspect("lib:backend=epoll", InspectLevel::debug, "2026-11");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(fingerprints(*r.inspection), fingerprints(b, "lib:backend=epoll@linux-amd64-gcc"));
    for (const auto& j : r.inspection->jobs) EXPECT_TRUE(j.cached) << j.name;
    // -s selects the debug level without -vv.
    auto [code, text] = cli({"-s", "2026-11", "lib:backend=epoll"});
    EXPECT_EQ(code, 0) << text;
    EXPECT_NE(text.find("      fingerprint  "), std::string::npos) << text;
    EXPECT_NE(text.find("      influences"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S08_JsonOutputForTools) {
    auto [code, text] = cli({"--json", "lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_TRUE(text.starts_with("{\"task\":\"lib\"")) << text;
    EXPECT_NE(text.find("\"name\":\"backend\",\"type\":\"string\",\"doc\":\"\",\"allowed\":[\"epoll\",\"uring\"]"), std::string::npos) << text;
    EXPECT_NE(text.find("\"instance\":{\"name\":\"lib:backend=epoll@linux-amd64-gcc\""), std::string::npos) << text;
    // Everything the debug level shows, without -vv.
    for (const char* s : {"\"inputs\":[", "\"command\":[", "\"influences\":{"}) EXPECT_NE(text.find(s), std::string::npos) << s << "\n" << text;
}

TEST_F(InspectTest, ENGINE009_S09_InspectingChangesNothing) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    ASSERT_EQ(build("lib:backend=epoll").exit_code, 0);
    auto snapshot = [&] {
        std::map<std::string, std::string> out;
        for (const std::string& root : {Join(ws, ".jolt"), cache}) {
            for (const auto& rel : WalkTree(root)) {
                std::string p = Join(root, rel);
                if (!IsRegular(p)) continue;
                out[p] = ReadFile(p) + "@" + std::to_string(ModTime(p));
            }
        }
        return out;
    };
    auto before = snapshot();
    // Files the build hashed within 2 s of their last change aren't kept in
    // the digest index (DIST-001); now older, inspecting hashes them again
    // and would keep them, which mustn't change the cache's directory.
    for (const char* f : {"lib/a.cpp", "lib/x.h", "zlib/z.cpp"}) SetModTime(Join(ws, f), ModTime(Join(ws, f)) - 3600LL * 1000000000LL);
    auto r = inspect("lib:backend=epoll");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto after = snapshot();
    // The toolchain identity cache may be written; nothing else changes.
    std::erase_if(before, [](const auto& kv) { return kv.first.find("/toolchains/") != std::string::npos; });
    std::erase_if(after, [](const auto& kv) { return kv.first.find("/toolchains/") != std::string::npos; });
    EXPECT_EQ(before, after);
}

TEST_F(InspectTest, ENGINE009_AnUnknownTaskIsReportedAsJoltBuildReportsIt) {
    auto r = inspect("nosuch");
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("there is no task named \"nosuch\""), std::string::npos) << errors(r);
}

TEST_F(InspectTest, ENGINE009_S10_TheDefaultLevelShowsNoJobsAndFingerprintsNothing) {
    // A toolchain that isn't installed: discovering it would fail.
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc99"
}
)");
    write("rules/toolchains.rules", "toolchain gcc99 : gcc { version = \"99\" }\n");
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(r.inspection->has_instance);
    EXPECT_TRUE(r.inspection->jobs.empty());
    auto [code, text] = cli({"lib:backend=epoll"});
    EXPECT_EQ(code, 0) << text;
    for (const char* s : {"Parameters", "Dependencies", "Rules", "Artifacts"}) EXPECT_NE(text.find(s), std::string::npos) << s << "\n" << text;
    for (const char* s : {"Jobs", "fingerprint", "command", "gcc99"}) EXPECT_EQ(text.find(s), std::string::npos) << s << "\n" << text;
    // The debug level does discover it, and says why it can't.
    auto d = inspect("lib:backend=epoll", InspectLevel::debug);
    ASSERT_FALSE(d.inspection->jobs.empty());
    EXPECT_NE(d.inspection->jobs[0].waits_for.at(0).find("the toolchain \"gcc99\" of version 99"), std::string::npos)
        << d.inspection->jobs[0].waits_for.at(0);
}

TEST_F(InspectTest, ENGINE009_S11_TheVerboseLevelShowsEachJobsKindAndNameOnly) {
    auto r = inspect("lib:backend=epoll", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_EQ(r.inspection->jobs.size(), 2u);
    EXPECT_EQ(r.inspection->jobs[0].kind, "cxx.compile");
    EXPECT_EQ(r.inspection->jobs[0].name, "lib:backend=epoll@linux-amd64-gcc cxx.compile a.cpp.o");
    for (const auto& j : r.inspection->jobs) {
        EXPECT_FALSE(j.fingerprint) << j.name;
        EXPECT_TRUE(j.inputs.empty() && j.outputs.empty() && j.command.empty()) << j.name;
    }
    auto [code, text] = cli({"-v", "lib:backend=epoll"});
    EXPECT_EQ(code, 0) << text;
    EXPECT_NE(text.find("lib:backend=epoll@linux-amd64-gcc cxx.compile a.cpp.o"), std::string::npos) << text;
    EXPECT_NE(text.find("cxx.archive"), std::string::npos) << text;
    for (const char* s : {"fingerprint", "inputs", "outputs", "command"}) EXPECT_EQ(text.find(s), std::string::npos) << s << "\n" << text;
}

TEST_F(InspectTest, ENGINE009_InfluenceIsNoLongerAnOption) {
    for (const char* flag : {"-i", "--influence"}) {
        auto [code, text] = cli({flag, "lib:backend=epoll"});
        EXPECT_NE(code, 0) << flag << "\n" << text;
        EXPECT_NE(text.find(flag[1] == '-' ? "influence" : "i"), std::string::npos) << text;
    }
}

// ---- rule params, per-file values and definitions (ENGINE-009 S12-S17)

namespace {

const jolt::dsl::RuleParamValue* ruleParam(const Inspection& in, const std::string& rule, const std::string& name) {
    for (const auto& r : in.rule_params) {
        if (r.rule != rule) continue;
        for (const auto& p : r.params) {
            if (p.name == name) return &p;
        }
    }
    return nullptr;
}

std::vector<jolt::dsl::Value> strings(std::initializer_list<const char*> v) {
    std::vector<jolt::dsl::Value> out;
    for (const char* s : v) out.push_back(jolt::dsl::Value::String(s));
    return out;
}

// lib with the preset "strict" (S12, S13): cxx.sources stays on line 8.
std::string libWithPreset(const std::string& extra, const std::string& preset) {
    return std::string(R"(# The network library.
task lib {
  # Build with assertions.
  param debug: bool = false
  param backend: string in ["epoll", "uring"]
  use rule.cxx.library
  requires    = [private zlib]
  cxx.sources = ["a.cpp"]
  cxx.headers = ["x.h"]
  use preset.strict
)") + extra + "}\n\npreset strict {\n" + preset + "}\n";
}

}  // namespace

TEST_F(InspectTest, ENGINE009_S12_EachRulesParamsWithTheirValuesAndWhereTheyCameFrom) {
    write("lib/jolt.build", libWithPreset("", "  cxx.warnings = error\n"));
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection& in = *r.inspection;
    ASSERT_EQ(in.rule_params.size(), 1u);
    EXPECT_EQ(in.rule_params[0].rule, "cxx.library");
    const auto* sources = ruleParam(in, "cxx.library", "cxx.sources");
    ASSERT_TRUE(sources);
    EXPECT_EQ(sources->value, jolt::dsl::Value::List({jolt::dsl::Value::Path("lib/a.cpp")}));
    EXPECT_EQ(sources->origin.kind, "task");
    EXPECT_EQ(sources->origin.name, "lib");
    EXPECT_EQ(sources->origin.file, "lib/jolt.build");
    EXPECT_EQ(sources->origin.pos.line, 8);
    const auto* warnings = ruleParam(in, "cxx.library", "cxx.warnings");
    ASSERT_TRUE(warnings);
    EXPECT_EQ(warnings->value, jolt::dsl::Value::String("error"));
    EXPECT_EQ(warnings->origin.kind, "preset");
    EXPECT_EQ(warnings->origin.name, "strict");
    EXPECT_EQ(warnings->origin.file, "lib/jolt.build");
    EXPECT_EQ(warnings->origin.pos.line, 14);
    const auto* std_ = ruleParam(in, "cxx.library", "cxx.std");
    ASSERT_TRUE(std_);
    EXPECT_EQ(std_->value, jolt::dsl::Value::String("c++20"));
    EXPECT_EQ(std_->origin.kind, "default");
    EXPECT_EQ(std_->origin.file, "<builtin>/cxx.rules");
    auto [code, text] = cli({"lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("  cxx.library\n"), std::string::npos) << text;
    EXPECT_NE(text.find("cxx.sources = [lib/a.cpp]  from the task \"lib\" at lib/jolt.build line 8\n"), std::string::npos) << text;
    EXPECT_NE(text.find("cxx.warnings = error  from the preset \"strict\" at lib/jolt.build line 14\n"), std::string::npos) << text;
    EXPECT_NE(text.find("cxx.std = c++20  from the param's default at <builtin>/cxx.rules line"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S13_AListBuiltBySeveralContributionsNamesTheLastOne) {
    write("lib/jolt.build", libWithPreset("  cxx.flags += [\"-DNDEBUG\"]\n", "  cxx.flags = [\"-Wshadow\"]\n"));
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* flags = ruleParam(*r.inspection, "cxx.library", "cxx.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->value, jolt::dsl::Value::List(strings({"-Wshadow", "-DNDEBUG"})));
    EXPECT_EQ(flags->origin.kind, "task");
    EXPECT_EQ(flags->origin.file, "lib/jolt.build");
    EXPECT_EQ(flags->origin.pos.line, 11);
    EXPECT_TRUE(flags->origin.others);
    auto [code, text] = cli({"lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("cxx.flags = [-Wshadow, -DNDEBUG]  from the task \"lib\" at lib/jolt.build line 11, and other contributions\n"),
              std::string::npos)
        << text;
}

TEST_F(InspectTest, ENGINE009_S14_PerFileValuesAreShownOnlyWhereTheyDiffer) {
    write("lib/jolt.build", R"(task lib {
  param backend: string in ["epoll", "uring"]
  use rule.cxx.library
  cxx.sources = ["a.cpp", "b.cpp", "c.cpp"]
  file "b.cpp" {
    cxx.defines += ["FAST"]
  }
}
)");
    write("lib/b.cpp", "int b() { return 2; }\n");
    write("lib/c.cpp", "int c() { return 3; }\n");
    auto r = inspect("lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const Inspection& in = *r.inspection;
    ASSERT_EQ(in.per_file.size(), 1u);
    EXPECT_EQ(in.per_file[0].source, jolt::dsl::Value::Path("lib/b.cpp"));
    ASSERT_EQ(in.per_file[0].params.size(), 1u);
    EXPECT_EQ(in.per_file[0].params[0].name, "cxx.defines");
    EXPECT_EQ(in.per_file[0].params[0].value, jolt::dsl::Value::List(strings({"FAST"})));
    EXPECT_EQ(in.per_file[0].params[0].file, "lib/jolt.build");
    EXPECT_EQ(in.per_file[0].params[0].pos.line, 5);
    auto [code, text] = cli({"lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    auto at = text.find("Per-file values\n");
    ASSERT_NE(at, std::string::npos) << text;
    std::string perFile = text.substr(at);
    EXPECT_NE(perFile.find("  lib/b.cpp\n    cxx.defines = [FAST]  from the file block at lib/jolt.build line 5\n"), std::string::npos) << text;
    EXPECT_EQ(perFile.find("a.cpp"), std::string::npos) << text;
    EXPECT_EQ(perFile.find("c.cpp"), std::string::npos) << text;
}

// The per-file values agree with what the jobs get when a use block's
// inherit, = or += decides about the file block's values (DSL-012 rule 11,
// S12-S14).
TEST_F(InspectTest, ENGINE009_PerFileValuesFollowTheUseBlockAsTheJobsDo) {
    auto perFile = [&](const std::string& block) {
        write("lib/jolt.build", "task lib {\n  param backend: string in [\"epoll\", \"uring\"]\n  use rule.cxx.library {\n" + block +
                                    "\n  }\n  cxx.sources = [\"a.cpp\", \"b.cpp\"]\n  file \"b.cpp\" {\n    cxx.defines += [\"FAST\"]\n  }\n}\n");
        write("lib/b.cpp", "int b() { return 2; }\n");
        auto r = inspect("lib:backend=epoll", InspectLevel::instance);
        EXPECT_EQ(r.exit_code, 0) << errors(r);
        return r.inspection ? r.inspection->per_file : decltype(r.inspection->per_file){};
    };
    EXPECT_TRUE(perFile("    inherit none\n    sources = cxx.sources").empty());  // S12
    EXPECT_TRUE(perFile("    defines = [\"Z\"]").empty());                        // S13
    auto plus = perFile("    defines += [\"Z\"]");                                // S14
    ASSERT_EQ(plus.size(), 1u);
    EXPECT_EQ(plus[0].source, jolt::dsl::Value::Path("lib/b.cpp"));
    ASSERT_EQ(plus[0].params.size(), 1u);
    EXPECT_EQ(plus[0].params[0].name, "cxx.defines");
    EXPECT_EQ(plus[0].params[0].value, jolt::dsl::Value::List(strings({"FAST", "Z"})));
}

TEST_F(InspectTest, ENGINE009_S15_ABuiltinRulesDefinition) {
    // A task that can't be evaluated: inspecting a definition evaluates none.
    write("broken/jolt.build", "task broken {\n  use rule.nosuch\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectDefinitions(o, "rule.cxx.library");
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? "" : r.errors[0]);
    ASSERT_EQ(r.definitions.size(), 1u);
    const Definition& d = r.definitions[0];
    EXPECT_TRUE(d.builtin);
    EXPECT_TRUE(d.file.empty());
    const Definition::Param* std_ = nullptr;
    const Definition::Param* defines = nullptr;
    for (const auto& p : d.params) {
        if (p.name == "cxx.std") std_ = &p;
        if (p.name == "cxx.defines") defines = &p;
    }
    ASSERT_TRUE(std_ && defines);
    EXPECT_EQ(std_->type, "string");
    ASSERT_TRUE(std_->allowed);
    EXPECT_EQ(*std_->allowed, jolt::dsl::Value::List(strings({"c++17", "c++20", "c++23", "c++26"})));
    ASSERT_TRUE(std_->default_value);
    EXPECT_EQ(*std_->default_value, jolt::dsl::Value::String("c++20"));
    EXPECT_FALSE(std_->per_file);
    EXPECT_TRUE(defines->per_file);
    auto [code, text] = cli({"rule.cxx.library"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_TRUE(text.starts_with("rule.cxx.library  (builtin)\n")) << text;
    EXPECT_NE(text.find("  cxx.std: string in [\"c++17\", \"c++20\", \"c++23\", \"c++26\"] = \"c++20\"\n"), std::string::npos) << text;
    EXPECT_NE(text.find("  cxx.defines: list<string> = [] per_file\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("nosuch"), std::string::npos) << text;
}

TEST_F(InspectTest, ENGINE009_S16_ASystemLibraryDefinedInTwoWorkspaces) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
  include        = ["third_party/go++"]
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/system.rules", "# zlib, from the system.\nsyslib zlib {\n  libs = [\"z\"]\n}\n");
    write("third_party/go++/jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("third_party/go++/rules/system.rules", "syslib zlib {\n  pkgconfig = \"zlib\"\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectDefinitions(o, "syslib.zlib");
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? "" : r.errors[0]);
    ASSERT_EQ(r.definitions.size(), 2u);
    EXPECT_EQ(r.definitions[0].workspace, "");
    EXPECT_EQ(r.definitions[0].file, "rules/system.rules");
    EXPECT_EQ(r.definitions[0].line, 2);
    EXPECT_EQ(r.definitions[0].doc, "zlib, from the system.");
    EXPECT_EQ(r.definitions[0].libs, std::vector<std::string>{"z"});
    EXPECT_EQ(r.definitions[1].workspace, "third_party/go++");
    EXPECT_EQ(r.definitions[1].file, "third_party/go++/rules/system.rules");
    EXPECT_EQ(r.definitions[1].line, 1);
    EXPECT_EQ(r.definitions[1].pkgconfig, "zlib");
    auto [code, text] = cli({"syslib.zlib"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("syslib.zlib  (rules/system.rules line 2)\n  zlib, from the system.\n\nLibs\n  z\n"), std::string::npos) << text;
    EXPECT_NE(text.find("syslib.zlib  (third_party/go++/rules/system.rules line 1, in the included workspace third_party/go++)\n"), std::string::npos)
        << text;
}

TEST_F(InspectTest, ENGINE009_S17_ADefinitionThatDoesntExist) {
    auto [code, text] = cli({"rule.cxx.libary"});
    EXPECT_EQ(code, 2) << text;
    EXPECT_NE(text.find("rule.cxx.libary"), std::string::npos) << text;
    for (const char* name : {"preset.nosuch", "host.nosuch", "syslib.nosuch"}) {
        auto [c, t] = cli({name});
        EXPECT_EQ(c, 2) << t;
        EXPECT_NE(t.find(name), std::string::npos) << t;
    }
}

TEST_F(InspectTest, ENGINE009_PresetAndHostDefinitions) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/tools.rules", "# Python, with its library.\nhost python3 {\n  dirs = [\"../lib/python3\", \"/usr/share/x\"]\n}\n");
    write("lib/jolt.build", std::string(libBuild) +
                                "\n# Strict warnings.\npreset strict {\n  use preset.base\n  cxx.warnings = error\n  cxx.flags   += [\"-Wshadow\"]\n}\n\npreset base {\n"
                                "  cxx.std = \"c++26\"\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto p = InspectDefinitions(o, "preset.strict");
    ASSERT_EQ(p.exit_code, 0) << (p.errors.empty() ? "" : p.errors[0]);
    ASSERT_EQ(p.definitions.size(), 1u);
    const Definition& d = p.definitions[0];
    EXPECT_EQ(d.file, "lib/jolt.build");
    EXPECT_EQ(d.line, 13);
    EXPECT_EQ(d.doc, "Strict warnings.");
    EXPECT_EQ(d.uses, std::vector<std::string>{"base"});
    ASSERT_EQ(d.values.size(), 2u);
    EXPECT_EQ(d.values[0].name, "cxx.warnings");
    EXPECT_EQ(d.values[0].op, "=");
    EXPECT_EQ(d.values[0].value, jolt::dsl::Value::String("error"));
    EXPECT_EQ(d.values[1].op, "+=");
    EXPECT_EQ(d.values[1].value, jolt::dsl::Value::List(strings({"-Wshadow"})));
    auto h = InspectDefinitions(o, "host.python3");
    ASSERT_EQ(h.exit_code, 0) << (h.errors.empty() ? "" : h.errors[0]);
    ASSERT_EQ(h.definitions.size(), 1u);
    EXPECT_EQ(h.definitions[0].doc, "Python, with its library.");
    EXPECT_EQ(h.definitions[0].dirs, (std::vector<std::string>{"../lib/python3", "/usr/share/x"}));
}

// ---- contracts/inspect.schema.json

namespace {

namespace json = gopp::json;

constexpr char schemaText[] = {
#embed "../../requirements/contracts/inspect.schema.json"
    , '\0'};

// The errors of validating v against a JSON Schema (draft 2020-12), as far
// as contracts/inspect.schema.json uses it: type, enum, required,
// properties, additionalProperties, items, anyOf, oneOf, not, $ref within
// the document, minimum and pattern.
class Validator {
public:
    explicit Validator(const json::Value& root) : root_(root) {}

    std::vector<std::string> Validate(const json::Value& v) {
        errors_.clear();
        check(v, root_, "$");
        return errors_;
    }

private:
    const json::Value& root_;
    std::vector<std::string> errors_;

    bool valid(const json::Value& v, const json::Value& s) {
        auto saved = std::move(errors_);
        errors_.clear();
        check(v, s, "");
        bool ok = errors_.empty();
        errors_ = std::move(saved);
        return ok;
    }

    static bool hasType(const json::Value& v, std::string_view t) {
        if (t == "object") return v.IsObject();
        if (t == "array") return v.IsArray();
        if (t == "string") return v.IsString();
        if (t == "boolean") return v.IsBool();
        if (t == "number") return v.IsNumber();
        if (t == "integer") return v.IsNumber() && v.AsNumber() == static_cast<double>(static_cast<long long>(v.AsNumber()));
        if (t == "null") return v.IsNull();
        return false;
    }

    void check(const json::Value& v, const json::Value& s, const std::string& at) {
        if (!s.IsObject()) return;
        if (const auto& ref = s["$ref"]; ref.IsString()) {
            std::string r = ref.AsString().str();
            if (!r.starts_with("#/")) {
                errors_.push_back(at + ": unsupported $ref " + r);
                return;
            }
            const json::Value* target = &root_;
            for (std::size_t from = 2; from <= r.size();) {
                auto slash = r.find('/', from);
                if (slash == std::string::npos) slash = r.size();
                target = &(*target)[std::string_view(r).substr(from, slash - from)];
                from = slash + 1;
            }
            check(v, *target, at);
        }
        if (const auto& t = s["type"]; t.IsString() && !hasType(v, t.AsString())) errors_.push_back(at + ": not of type " + t.AsString().str());
        if (const auto& e = s["enum"]; e.IsArray()) {
            bool found = false;
            for (const auto& x : e.AsArray()) found = found || x == v;
            if (!found) errors_.push_back(at + ": not one of the enum's values");
        }
        if (const auto& m = s["minimum"]; m.IsNumber() && v.IsNumber() && v.AsNumber() < m.AsNumber()) errors_.push_back(at + ": below the minimum");
        if (const auto& p = s["pattern"]; p.IsString() && v.IsString() && !std::regex_search(v.AsString().str(), std::regex(p.AsString().str()))) {
            errors_.push_back(at + ": doesn't match " + p.AsString().str());
        }
        if (const auto& a = s["anyOf"]; a.IsArray()) {
            bool any = false;
            for (const auto& x : a.AsArray()) any = any || valid(v, x);
            if (!any) errors_.push_back(at + ": matches none of anyOf");
        }
        if (const auto& o = s["oneOf"]; o.IsArray()) {
            int n = 0;
            for (const auto& x : o.AsArray()) n += valid(v, x) ? 1 : 0;
            if (n != 1) errors_.push_back(at + ": matches " + std::to_string(n) + " of oneOf");
        }
        if (const auto& n = s["not"]; n.IsObject() && valid(v, n)) errors_.push_back(at + ": matches not");
        if (v.IsObject()) {
            if (const auto& req = s["required"]; req.IsArray()) {
                for (const auto& k : req.AsArray()) {
                    if (!v.AsObject().contains(k.AsString())) errors_.push_back(at + ": lacks " + k.AsString().str());
                }
            }
            const auto& props = s["properties"];
            const auto& extra = s["additionalProperties"];
            for (const auto& [k, x] : v.AsObject()) {
                std::string here = at + "." + k.str();
                if (props.IsObject() && props.AsObject().contains(k)) check(x, props[k], here);
                else if (extra.IsBool() && !extra.AsBool()) errors_.push_back(here + ": not allowed");
                else if (extra.IsObject()) check(x, extra, here);
            }
        }
        if (v.IsArray()) {
            if (const auto& items = s["items"]; items.IsObject()) {
                for (std::size_t k = 0; k < v.size(); ++k) check(v[k], items, at + "[" + std::to_string(k) + "]");
            }
        }
    }
};

// The errors of validating text against contracts/inspect.schema.json, or
// "" if it is valid.
std::string validationErrors(const std::string& text) {
    json::Value schema, doc;
    if (json::Unmarshal(std::string_view(schemaText), &schema)) return "the schema doesn't parse";
    if (json::Unmarshal(std::string_view(text), &doc)) return "not one JSON document: " + text;
    std::string out;
    for (const auto& e : Validator(schema).Validate(doc)) out += e + "\n";
    return out;
}

}  // namespace

TEST_F(InspectTest, ENGINE009_Contract_TheValidatorRejectsWhatTheSchemaDoesnt) {
    EXPECT_NE(validationErrors("{\"task\":\"lib\"}"), "");                  // lacks file, line, doc and parameters
    EXPECT_NE(validationErrors("{\"definitions\":[],\"task\":\"x\"}"), "");  // a task and definitions
    EXPECT_NE(validationErrors("{\"definitions\":[{\"kind\":\"task\",\"name\":\"x\",\"builtin\":true,\"doc\":\"\"}]}"), "");
    EXPECT_NE(validationErrors("{\"task\":\"l\",\"file\":\"f\",\"line\":0,\"doc\":\"\",\"parameters\":[]}"), "");
    EXPECT_EQ(validationErrors("{\"definitions\":[{\"kind\":\"rule\",\"name\":\"x\",\"builtin\":true,\"doc\":\"\"}]}"), "");
}

// jolt inspect --json lists a task's session artifacts among its artifacts,
// and names them in session_artifacts; a task without any has no
// session_artifacts (ENGINE-016 rule 8).
TEST_F(InspectTest, ENGINE016_Rule8_JsonNamesTheSessionArtifacts) {
    write("smoke/jolt.build", R"(task smoke {
  export logs session {
    files = ["run.log"]
  }
  export notes {
    files = ["notes.txt"]
  }
}
)");
    write("smoke/run.log", "ran\n");
    write("smoke/notes.txt", "notes\n");
    auto [code, text] = cli({"--json", "smoke"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("\"artifacts\":{\"logs\":{\"files\":[\"run.log\"]},\"notes\":{\"files\":[\"notes.txt\"]}}"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("\"session_artifacts\":[\"logs\"]"), std::string::npos) << text;
    auto [lcode, ltext] = cli({"--json", "zlib"});
    ASSERT_EQ(lcode, 0) << ltext;
    EXPECT_EQ(validationErrors(ltext), "") << ltext;
    EXPECT_EQ(ltext.find("session_artifacts"), std::string::npos) << ltext;
}

TEST_F(InspectTest, ENGINE009_Contract_ATaskInstanceValidates) {
    write("lib/jolt.build", libWithPreset("  cxx.flags += [\"-DNDEBUG\"]\n  file \"a.cpp\" {\n    cxx.defines += [\"FAST\"]\n  }\n",
                                          "  cxx.flags = [\"-Wshadow\"]\n"));
    auto [code, text] = cli({"--json", "lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("\"rule_params\":[{\"rule\":\"cxx.library\",\"params\":[{\"name\":\"cxx.sources\",\"value\":[{\"path\":\"lib/a.cpp\"}],"
                        "\"origin\":{\"kind\":\"task\",\"name\":\"lib\",\"file\":\"lib/jolt.build\",\"line\":8,\"others\":false}}"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("{\"name\":\"cxx.flags\",\"value\":[\"-Wshadow\",\"-DNDEBUG\"],\"origin\":{\"kind\":\"task\",\"name\":\"lib\",\"file\":\"lib/"
                        "jolt.build\",\"line\":11,\"others\":true}}"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("{\"name\":\"cxx.std\",\"value\":\"c++20\",\"origin\":{\"kind\":\"default\",\"file\":\"<builtin>/cxx.rules\",\"line\":"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("\"per_file\":[{\"source\":\"lib/a.cpp\",\"params\":[{\"name\":\"cxx.defines\",\"value\":[\"FAST\"],\"file\":\"lib/"
                        "jolt.build\",\"line\":12}]}]"),
              std::string::npos)
        << text;
}

// jolt inspect --json gives a value from -d the origin of the option, as given
// (DSL-004 rule 25, user decision 2026-12-11); a bound value has none.
TEST_F(InspectTest, DSL004_S23_JsonGivesAValueFromDTheOriginOfTheOption) {
    auto [code, text] = cli({"--json", "-d", "lib:debug=true", "lib:backend=epoll"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("\"name\":\"debug\",\"type\":\"bool\",\"doc\":\"Build with assertions.\",\"default\":false,\"value\":true,\"is_default\":false,"
                        "\"origin\":{\"kind\":\"option\",\"name\":\"-d lib:debug=true\",\"others\":false}}"),
              std::string::npos)
        << text;
    auto backend = text.find("\"name\":\"backend\"");
    ASSERT_NE(backend, std::string::npos) << text;
    auto end = text.find('}', backend);
    EXPECT_EQ(text.substr(backend, end - backend).find("\"origin\""), std::string::npos) << text;
    // --default is named by its long name.
    auto [lcode, ltext] = cli({"--json", "--default=lib:debug=true", "lib:backend=epoll"});
    ASSERT_EQ(lcode, 0) << ltext;
    EXPECT_NE(ltext.find("\"origin\":{\"kind\":\"option\",\"name\":\"--default lib:debug=true\",\"others\":false}"), std::string::npos) << ltext;
}

TEST_F(InspectTest, ENGINE009_Contract_AnUnboundParameterValidates) {
    auto [code, text] = cli({"--json", "lib"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
}

TEST_F(InspectTest, ENGINE009_Contract_DefinitionsValidate) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/tools.rules", "host python3 {\n  dirs = [\"../lib/python3\"]\n}\nsyslib zlib {\n  libs = [\"z\"]\n}\nsyslib glib {\n  pkgconfig = \"glib-2.0\"\n}\n");
    write("lib/jolt.build", std::string(libBuild) + "\npreset strict {\n  use preset.base\n  cxx.warnings = error\n}\n\npreset base {\n  cxx.std = \"c++26\"\n}\n");
    for (const char* name : {"rule.cxx.library", "rule.cxx.executable", "preset.strict", "host.python3", "syslib.zlib", "syslib.glib"}) {
        auto [code, text] = cli({"--json", name});
        ASSERT_EQ(code, 0) << name << "\n" << text;
        EXPECT_TRUE(text.starts_with("{\"definitions\":[{")) << text;
        EXPECT_EQ(validationErrors(text), "") << name << "\n" << text;
    }
    auto [code, text] = cli({"--json", "rule.cxx.library"});
    EXPECT_NE(text.find("{\"name\":\"cxx.std\",\"type\":\"string\",\"allowed\":[\"c++17\",\"c++20\",\"c++23\",\"c++26\"],\"default\":\"c++20\","
                        "\"per_file\":false,\"doc\":\"\"}"),
              std::string::npos)
        << text;
}

// jolt inspect names an override as the origin of a value it gave
// (DSL-028 rule 10, ENGINE-009), in text and in --json, which validates.
TEST_F(InspectTest, DSL028_S12_JoltInspectNamesAnOverrideAsTheOriginOfAValue) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [\"pkgs\"]\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("pkgs/jolt.workspace", "workspace { default_config = linux-amd64-gcc }\n");
    write("pkgs/zlib/jolt.build", "task zlib.src {\n  use rule.http.get\n  http.url    = \"https://example.org/zlib-1.3.2.tar.gz\"\n"
                                  "  http.sha256 = \"b99a0b86c0ba9360ec7e78c4f1e43b1cbdf1e6936c8fa0f6835c0cd694a495a1\"\n}\n");
    write("app/jolt.build", "override task zlib.src {\n  http.url = \"https://example.org/zlib-1.3.1.tar.gz\"\n  use rule.http.get { strip = 1 }\n}\n");
    auto r = inspect("zlib.src", InspectLevel::instance);
    ASSERT_TRUE(r.inspection) << errors(r);
    const auto* url = ruleParam(*r.inspection, "http.get", "http.url");
    ASSERT_TRUE(url);
    EXPECT_EQ(url->value, jolt::dsl::Value::String("https://example.org/zlib-1.3.1.tar.gz"));
    EXPECT_EQ(url->origin.kind, "override");
    EXPECT_EQ(url->origin.name, "zlib.src");
    EXPECT_EQ(url->origin.file, "app/jolt.build");
    EXPECT_EQ(url->origin.pos.line, 2);
    // A value its use block gave is the override's too.
    const auto* strip = ruleParam(*r.inspection, "http.get", "http.strip");
    ASSERT_TRUE(strip);
    EXPECT_EQ(strip->origin.kind, "override");
    EXPECT_EQ(strip->origin.pos.line, 3);
    // The task's own value is still the task's.
    const auto* sha = ruleParam(*r.inspection, "http.get", "http.sha256");
    ASSERT_TRUE(sha);
    EXPECT_EQ(sha->origin.kind, "task");
    auto [code, text] = cli({"zlib.src"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("http.url = https://example.org/zlib-1.3.1.tar.gz  from the override of the task \"zlib.src\" at app/jolt.build line 2"),
              std::string::npos)
        << text;
    auto [jcode, json] = cli({"--json", "zlib.src"});
    ASSERT_EQ(jcode, 0) << json;
    EXPECT_EQ(validationErrors(json), "") << json;
    EXPECT_NE(json.find("{\"name\":\"http.url\",\"value\":\"https://example.org/zlib-1.3.1.tar.gz\",\"origin\":{\"kind\":\"override\",\"name\":\"zlib.src\","
                        "\"file\":\"app/jolt.build\",\"line\":2,"),
              std::string::npos)
        << json;
}

// ENGINE-009 rule 9: the files a job writes before it runs (here a python
// job's bootstrap and values, DSL-025) are shown as files with their lines,
// not as arguments.
TEST_F(InspectTest, ENGINE009_S05_TheFilesAJobWritesBeforeItRunsAreShownAsFiles) {
    if (!OnPath("python3")) GTEST_SKIP() << "no python3 on PATH";
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/gen.rules", "rule gen {\n  param version: string\n  job {\n    outputs = [\"v.txt\"]\n    run     = python { (out / \"v.txt\").write_text(version) }\n  }\n}\n");
    write("gen/jolt.build", "task gen {\n  use rule.gen { version = \"1.2\" }\n}\n");
    auto [code, text] = cli({"-vv", "gen"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("        file            jolt-python.py ("), std::string::npos) << text;
    EXPECT_NE(text.find("        file            jolt-python-values ("), std::string::npos) << text;
    EXPECT_NE(text.find("          line          import sys"), std::string::npos) << text;
    // No marker byte or bootstrap line is shown as an argument.
    EXPECT_EQ(text.find('\x1f'), std::string::npos) << text;
    EXPECT_EQ(text.find('\x01'), std::string::npos) << text;
    EXPECT_EQ(text.find("argument        import"), std::string::npos) << text;
}

// jolt inspect shows keep_going and after_failure among a job's fields when
// they are true, and --json gives them as the job's booleans keep_going and
// after_failure, absent when false (ENGINE-018 rule 10, inspect.schema.json).
TEST_F(InspectTest, ENGINE018_Rule10_InspectShowsKeepGoingAndAfterFailure) {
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
    write("build/rules/shard.rules", R"(rule shard {
  job {
    keep_going = true
    outputs    = ["shard0.xml"]
    run        = ["test", "${out}/shard0.xml"]
  }
  job {
    after_failure = true
    inputs        = outputs("shard0.xml")
    outputs       = ["merged.xml"]
    run           = ["merge", "${out}/merged.xml"] + outputs("shard0.xml")
  }
  job {
    outputs = ["plain.txt"]
    run     = ["plain", "${out}/plain.txt"]
  }
}
)");
    write("tests/jolt.build", "task unittests {\n  use rule.shard\n}\n");
    auto [code, text] = cli({"--json", "unittests"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    // A job's object, from its outputs to the next job's.
    auto job = [&](const std::string& output) {
        std::size_t at = text.find("\"outputs\":[\"" + output + "\"]");
        if (at == std::string::npos) return std::string();
        return text.substr(at, text.find("{\"kind\":", at) - at);
    };
    EXPECT_NE(job("shard0.xml").find("\"keep_going\":true"), std::string::npos) << text;
    EXPECT_EQ(job("shard0.xml").find("after_failure"), std::string::npos) << text;
    EXPECT_NE(job("merged.xml").find("\"after_failure\":true"), std::string::npos) << text;
    EXPECT_EQ(job("merged.xml").find("keep_going"), std::string::npos) << text;
    EXPECT_NE(job("plain.txt"), "") << text;
    EXPECT_EQ(job("plain.txt").find("keep_going"), std::string::npos) << text;
    EXPECT_EQ(job("plain.txt").find("after_failure"), std::string::npos) << text;
    // Among the fields of the text, when true.
    auto [tcode, shown] = cli({"-vv", "unittests"});
    ASSERT_EQ(tcode, 0) << shown;
    EXPECT_NE(shown.find("      keep_going   true\n"), std::string::npos) << shown;
    EXPECT_NE(shown.find("      after_failure true\n"), std::string::npos) << shown;
    EXPECT_EQ(shown.find("keep_going   false"), std::string::npos) << shown;
}

// none (DSL-033) is the JSON null of $defs.value: a task param's default and
// value, and a rule param's value, validate against the schema.
TEST_F(InspectTest, DSL033_Contract_NoneIsNullInTheJson) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("rules/gen.rules", "rule gen {\n  param header: path? = none\n}\n");
    write("opt/jolt.build", "task opt {\n  param suffix: string? = none\n  use rule.gen\n}\n");
    auto [code, text] = cli({"--json", "opt"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("\"name\":\"gen.header\",\"value\":null"), std::string::npos) << text;
    EXPECT_NE(text.find("\"default\":null"), std::string::npos) << text;
}

// An enum value (DSL-041 rule 10) is a string of $defs.value, its type the
// type as written and its names the param's allowed: a task's and a rule's
// definition validate against the schema.
TEST_F(InspectTest, DSL041_Contract_AnEnumValueIsAStringInTheJson) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("rules/warn.rules", "rule warn {\n  param warnings: enum { default, all, extra } = default\n}\n");
    write("opt/jolt.build", "task opt {\n  param level: enum { all, extra } = all\n  use rule.warn\n  warn.warnings = extra\n}\n");
    auto [code, text] = cli({"--json", "opt"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("\"name\":\"warn.warnings\",\"value\":\"extra\""), std::string::npos) << text;
    EXPECT_NE(text.find("\"type\":\"enum { all, extra }\""), std::string::npos) << text;
    EXPECT_NE(text.find("\"allowed\":[\"all\",\"extra\"]"), std::string::npos) << text;
    auto [rcode, rule] = cli({"--json", "rule.warn"});
    ASSERT_EQ(rcode, 0) << rule;
    EXPECT_EQ(validationErrors(rule), "") << rule;
    EXPECT_NE(rule.find("\"allowed\":[\"default\",\"all\",\"extra\"]"), std::string::npos) << rule;
}

// The builtin rules' enum params (DSL-042 rule 8): the type is the enum type
// as a string, the value and the allowed values the strings they were.
TEST_F(InspectTest, DSL042_Contract_ABuiltinRulesEnumParamsValidate) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("rules/.keep", "");
    write("opt/a.cpp", "int a() { return 1; }\n");
    write("opt/jolt.build", "task opt {\n  use rule.cxx.library\n  cxx.sources  = [\"a.cpp\"]\n  cxx.warnings = all\n}\n");
    auto [code, text] = cli({"--json", "opt"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("\"name\":\"cxx.warnings\",\"value\":\"all\""), std::string::npos) << text;
    auto [rcode, rule] = cli({"--json", "rule.cxx.library"});
    ASSERT_EQ(rcode, 0) << rule;
    EXPECT_EQ(validationErrors(rule), "") << rule;
    EXPECT_NE(rule.find("\"name\":\"cxx.warnings\",\"type\":\"enum { default, all, error, strict }\",\"allowed\":[\"default\",\"all\",\"error\",\"strict\"],"
                        "\"default\":\"default\""),
              std::string::npos)
        << rule;
}

// DSL-043 rule 10: a param with a range has min, max or both in jolt
// inspect --json, and no allowed, for a task's param and for a rule's.
TEST_F(InspectTest, DSL043_S15_JoltInspectJsonGivesTheBoundsAsMinAndMax) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/gen.rules", "rule gen.run {\n  param repeat: int in 1.. = 1\n  param seed: int in 0..99999 = 0\n}\n");
    write("lib/jolt.build", "task lib {\n  param jobs: int in 1..64 = 4\n  param level: int in ..9 = 6\n  param retries: int? in 1.. = none\n  param width: int in [8, 16] = 8\n}\n");
    auto [code, text] = cli({"--json", "lib"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_EQ(validationErrors(text), "") << text;
    EXPECT_NE(text.find("{\"name\":\"jobs\",\"type\":\"int\",\"doc\":\"\",\"min\":1,\"max\":64,\"default\":4,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"name\":\"level\",\"type\":\"int\",\"doc\":\"\",\"max\":9,\"default\":6,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"name\":\"retries\",\"type\":\"int?\",\"doc\":\"\",\"min\":1,\"default\":null,"), std::string::npos) << text;
    // A list of allowed values is as before: allowed, and no bounds.
    EXPECT_NE(text.find("{\"name\":\"width\",\"type\":\"int\",\"doc\":\"\",\"allowed\":[8,16],\"default\":8,"), std::string::npos) << text;
    auto [rcode, rtext] = cli({"--json", "rule.gen.run"});
    ASSERT_EQ(rcode, 0) << rtext;
    EXPECT_EQ(validationErrors(rtext), "") << rtext;
    EXPECT_NE(rtext.find("{\"name\":\"gen.repeat\",\"type\":\"int\",\"min\":1,\"default\":1,"), std::string::npos) << rtext;
    EXPECT_NE(rtext.find("{\"name\":\"gen.seed\",\"type\":\"int\",\"min\":0,\"max\":99999,\"default\":0,"), std::string::npos) << rtext;
    // The schema takes integers only.
    EXPECT_NE(validationErrors("{\"task\":\"l\",\"file\":\"f\",\"line\":1,\"doc\":\"\",\"parameters\":[{\"name\":\"n\",\"type\":\"int\",\"doc\":\"\",\"min\":\"1\"}]}"), "");
}
