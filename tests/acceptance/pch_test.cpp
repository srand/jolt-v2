// End-to-end tests of precompiled headers (CXX-016) with the
// configuration's gcc, and the clang on PATH where there is one. The msvc
// scenario (S03) is in msvc_test.cpp, the cluster's (S12) in
// cluster_test.cpp; the commands of every toolchain are checked at the
// argument level in tests/cxx/pch_test.cpp.
#include "cxx/primitives.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;
namespace json = gopp::json;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}

config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}
)";

// The Background: neither source includes pch.hpp, which includes <vector>
// and config.hpp, a header of the task (IDENT-002).
const char* buildText = R"(task core {
  use rule.cxx.library
  cxx.sources = ["src/a.cpp", "src/b.cpp"]
  cxx.headers = ["src/config.hpp"]
  cxx.pch     = "src/pch.hpp"
}
)";

class PchTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "pch-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspaceText);
        write("build/rules/.keep", "");
        write("core/jolt.build", buildText);
        write("core/src/pch.hpp", "#pragma once\n#include <vector>\n#include \"config.hpp\"\n");
        write("core/src/config.hpp", "#pragma once\nconstexpr int base = 40;\n");
        write("core/src/a.cpp", "int a() { std::vector<int> v{base, 1}; return v[0] + v[1]; }\n");
        write("core/src/b.cpp", "int b() { std::vector<int> v{base}; return v[0]; }\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void replace(const std::string& rel, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, rel));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(rel, s);
    }
    // Adds lines to the body of core.
    void set(const std::string& lines) { replace("core/jolt.build", "task core {\n", "task core {\n" + lines); }

    SessionResult run(std::vector<std::string> requests, bool compdb = false) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        if (compdb) o.compdb = std::string();
        o.stage_after = std::chrono::hours(1);
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The declared jobs of core of a kind.
    static std::vector<const jolt::dsl::DeclaredJob*> jobsOf(const SessionResult& r, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            if (!i.name.starts_with("core")) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static const jolt::dsl::DeclaredJob* compileOf(const SessionResult& r, const std::string& source) {
        for (const auto* j : jobsOf(r, "cxx.compile")) {
            if (j->fields.at("source").text.ends_with(source)) return j;
        }
        return nullptr;
    }
    // The arguments as one string: text, ${placeholder}, <path> and
    // <producer:path>.
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            s += " ";
            for (const auto& seg : a.segments) {
                if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
                if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
                if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + (seg.producer.empty() ? "" : seg.producer + ":") + seg.text + ">";
            }
        }
        return s + " ";
    }
    // Whether a job reads an output of the job id.
    static bool reads(const jolt::dsl::DeclaredJob& j, const std::string& id) {
        for (const auto& a : j.run) {
            for (const auto& seg : a.segments) {
                if (seg.producer == id) return true;
            }
        }
        return false;
    }
    // The jobs that ran a command, by kind and output.
    static std::vector<std::string> ran(const SessionResult& r, const std::string& kind) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.started != 0 && j.name.find(" " + kind + " ") != std::string::npos) out.push_back(j.name.substr(j.name.rfind(' ') + 1));
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    static const JobInfo* info(const SessionResult& r, const std::string& kind, const std::string& output) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(" " + kind + " ") != std::string::npos && j.name.ends_with(" " + output)) return &j;
        }
        return nullptr;
    }
    static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
};

}  // namespace

TEST_F(PchTest, CXX016_S01_GccPrecompilesTheHeaderOnceAndEveryCxxCompileUsesIt) {
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pch = jobsOf(r, "cxx.pch");
    ASSERT_EQ(pch.size(), 1u);
    EXPECT_TRUE(has(args(*pch[0]), " -x c++-header ")) << args(*pch[0]);
    EXPECT_TRUE(has(args(*pch[0]), " <core/src/pch.hpp> -o ${out}/pch.hpp.gch ")) << args(*pch[0]);
    EXPECT_EQ(pch[0]->outputs, std::vector<std::string>{"pch.hpp.gch"});
    const JobInfo* made = info(r, "cxx.pch", "pch.hpp.gch");
    ASSERT_NE(made, nullptr);
    for (const char* src : {"src/a.cpp", "src/b.cpp"}) {
        const auto* c = compileOf(r, src);
        ASSERT_NE(c, nullptr) << src;
        EXPECT_TRUE(has(args(*c), " -include <" + pch[0]->id + ":pch.hpp.gch>${cxx.gch_stem} -Winvalid-pch ")) << args(*c);
        // It started once the cxx.pch job had succeeded.
        const JobInfo* ci = info(r, "cxx.compile", std::string(src) + ".o");
        ASSERT_NE(ci, nullptr) << src;
        EXPECT_GT(ci->started, made->finished) << src;
    }
    EXPECT_EQ(ran(r, "cxx.compile"), (std::vector<std::string>{"src/a.cpp.o", "src/b.cpp.o"}));
    // The precompiled header is in no artifact of the task (rule 13).
    for (const auto& f : WalkTree(Join(ws, ".jolt/out/linux-amd64-gcc/core"))) EXPECT_FALSE(f.ends_with(".gch")) << f;
}

TEST_F(PchTest, CXX016_S02_ClangUsesThePrecompiledHeaderWithIncludePch) {
    if (!OnPath("clang") || !OnPath("clang++")) GTEST_SKIP() << "no clang on PATH";
    auto r = run({"core@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pch = jobsOf(r, "cxx.pch");
    ASSERT_EQ(pch.size(), 1u);
    EXPECT_EQ(pch[0]->outputs, std::vector<std::string>{"pch.hpp.pch"});
    EXPECT_TRUE(has(args(*pch[0]), " -Xclang -fno-pch-timestamp ")) << args(*pch[0]);
    for (const char* src : {"src/a.cpp", "src/b.cpp"}) {
        const auto* c = compileOf(r, src);
        ASSERT_NE(c, nullptr) << src;
        EXPECT_TRUE(has(args(*c), " -include-pch <" + pch[0]->id + ":pch.hpp.pch> ")) << args(*c);
    }
}

TEST_F(PchTest, CXX016_S04_ASourceWithItsOwnDefinesCompilesTheHeaderFromItsText) {
    replace("core/jolt.build", "}\n", "  file \"src/b.cpp\" {\n    cxx.defines += [\"FAST\"]\n  }\n}\n");
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pch = jobsOf(r, "cxx.pch");
    ASSERT_EQ(pch.size(), 1u);
    const auto* a = compileOf(r, "src/a.cpp");
    const auto* b = compileOf(r, "src/b.cpp");
    ASSERT_TRUE(a && b);
    EXPECT_TRUE(reads(*a, pch[0]->id)) << args(*a);
    EXPECT_TRUE(has(args(*b), " -DFAST ")) << args(*b);
    EXPECT_TRUE(has(args(*b), " -include <core/src/pch.hpp> ")) << args(*b);
    EXPECT_FALSE(reads(*b, pch[0]->id)) << args(*b);
    EXPECT_FALSE(b->fields.contains(jolt::cxx::PrecompiledField));
    EXPECT_FALSE(has(args(*b), "-Winvalid-pch")) << args(*b);
}

TEST_F(PchTest, CXX016_S04_WithoutACompileThatUsesItThereIsNoCxxPchJob) {
    // Rule 4: every source has values of its own.
    replace("core/jolt.build", "}\n", "  file \"src/*.cpp\" {\n    cxx.defines += [\"FAST\"]\n  }\n}\n");
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobsOf(r, "cxx.pch").empty());
    EXPECT_TRUE(has(args(*compileOf(r, "src/a.cpp")), " -include <core/src/pch.hpp> "));
}

TEST_F(PchTest, CXX016_S05_CCompilesUseCxxCPchAndNotCxxPch) {
    replace("core/jolt.build", "\"src/b.cpp\"]", "\"src/b.cpp\", \"src/util.c\"]");
    set("  cxx.c_pch = \"src/pch.h\"\n");
    write("core/src/pch.h", "#pragma once\n#include <stdio.h>\n#define UTIL 2\n");
    write("core/src/util.c", "int util(void) { return UTIL + (stdout != 0); }\n");
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pch = jobsOf(r, "cxx.pch");
    ASSERT_EQ(pch.size(), 2u);
    const jolt::dsl::DeclaredJob* cxx = nullptr;
    const jolt::dsl::DeclaredJob* c = nullptr;
    for (const auto* j : pch) (has(args(*j), " -x c++-header ") ? cxx : c) = j;
    ASSERT_TRUE(cxx && c);
    EXPECT_TRUE(has(args(*cxx), " <core/src/pch.hpp> ")) << args(*cxx);
    EXPECT_TRUE(has(args(*c), " -x c-header ")) << args(*c);
    EXPECT_TRUE(has(args(*c), " <core/src/pch.h> ")) << args(*c);
    const auto* util = compileOf(r, "src/util.c");
    ASSERT_NE(util, nullptr);
    EXPECT_TRUE(has(args(*util), " -include <" + c->id + ":pch.h.gch>${cxx.gch_stem} ")) << args(*util);
    EXPECT_FALSE(has(args(*util), "pch.hpp")) << args(*util);
    EXPECT_FALSE(reads(*util, cxx->id));
}

TEST_F(PchTest, CXX016_S06_EditingAHeaderThatThePrecompiledHeaderReadsRunsItsUsersAgain) {
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    write("core/src/config.hpp", "#pragma once\nconstexpr int base = 41;\n");
    r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r, "cxx.pch"), std::vector<std::string>{"pch.hpp.gch"});
    EXPECT_EQ(ran(r, "cxx.compile"), (std::vector<std::string>{"src/a.cpp.o", "src/b.cpp.o"}));
}

TEST_F(PchTest, CXX016_S07_EditingOneSourceReusesTheCachedPrecompiledHeader) {
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    write("core/src/a.cpp", "int a() { std::vector<int> v{base, 2}; return v[0] + v[1]; }\n");
    r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, "cxx.pch").empty());
    EXPECT_EQ(ran(r, "cxx.compile"), std::vector<std::string>{"src/a.cpp.o"});
    EXPECT_EQ(ran(r, "cxx.archive"), std::vector<std::string>{"libcore.a"});
}

TEST_F(PchTest, CXX016_S08_APrecompiledHeaderWithModulesIsAnError) {
    set("  cxx.modules = true\n");
    auto r = run({"core"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "\"core\"")) << e;
    EXPECT_TRUE(has(e, "cxx.pch")) << e;
    EXPECT_TRUE(has(e, "cxx.modules")) << e;
    EXPECT_TRUE(has(e, "core/jolt.build:")) << e;
}

TEST_F(PchTest, CXX016_S09_NoneClearsAPrecompiledHeaderAPresetGave) {
    write("core/jolt.build", "preset fast {\n  cxx.pch = \"src/pch.hpp\"\n}\n\ntask core {\n  use rule.cxx.library\n  use preset.fast\n"
                             "  cxx.sources = [\"src/a.cpp\", \"src/b.cpp\"]\n  cxx.headers = [\"src/config.hpp\", \"src/pch.hpp\"]\n  cxx.pch     = none\n}\n");
    // The sources compile without it, as they include nothing.
    write("core/src/a.cpp", "#include \"pch.hpp\"\nint a() { std::vector<int> v{base, 1}; return v[0] + v[1]; }\n");
    write("core/src/b.cpp", "#include \"pch.hpp\"\nint b() { std::vector<int> v{base}; return v[0]; }\n");
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobsOf(r, "cxx.pch").empty());
    for (const char* src : {"src/a.cpp", "src/b.cpp"}) {
        const auto* c = compileOf(r, src);
        ASSERT_NE(c, nullptr);
        EXPECT_FALSE(has(args(*c), "-include")) << args(*c);
    }
}

TEST_F(PchTest, CXX016_S10_TheCompilationDatabaseForceIncludesTheHeaderInsteadOfThePrecompiledHeader) {
    auto r = run({"core"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    json::Value v;
    ASSERT_FALSE(json::Unmarshal(db, &v)) << db;
    ASSERT_TRUE(v.IsArray()) << db;
    std::size_t n = 0;
    for (const auto& e : v.AsArray()) {
        ++n;
        std::vector<std::string> a;
        for (const auto& x : e["arguments"].AsArray()) a.push_back(x.AsString().str());
        auto at = std::find(a.begin(), a.end(), "-include");
        ASSERT_NE(at, a.end()) << db;
        ASSERT_NE(at + 1, a.end());
        EXPECT_EQ(*(at + 1), Join(ws, "core/src/pch.hpp")) << db;
        for (const auto& x : a) {
            EXPECT_NE(x, "-Winvalid-pch");
            EXPECT_FALSE(x.ends_with(".gch") || x.ends_with("pch.hpp.gch")) << x;
        }
    }
    EXPECT_EQ(n, 2u) << db;
    // The cxx.pch job didn't run, nor any compile.
    EXPECT_TRUE(ran(r, "cxx.pch").empty());
    EXPECT_TRUE(ran(r, "cxx.compile").empty());
}

TEST_F(PchTest, CXX016_S11_ClangTidyChecksASourceWithTheHeaderForceIncluded) {
    if (!OnPath("clang") || !OnPath("clang++")) GTEST_SKIP() << "no clang on PATH";
    if (!OnPath("clang-tidy")) GTEST_SKIP() << "no clang-tidy on PATH: nix-shell provides one";
    write(".clang-tidy", "Checks: '-*,bugprone-*'\n");
    set("  use rule.cxx.tidy\n");
    auto r = run({"core@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto tidy = jobsOf(r, "cxx.tidy");
    ASSERT_EQ(tidy.size(), 2u);
    for (const auto* t : tidy) {
        EXPECT_TRUE(has(args(*t), " -include <core/src/pch.hpp> ")) << args(*t);
        EXPECT_FALSE(has(args(*t), "-include-pch")) << args(*t);
    }
    EXPECT_EQ(ran(r, "cxx.tidy").size(), 2u);
}

TEST_F(PchTest, CXX016_ACxxPchJobNeedsTheResourcesOfACompileUnlessTheTaskSetsItsOwn) {
    set("  resources cxx.compile {\n    cpus = 2\n  }\n");
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(jobsOf(r, "cxx.pch").size(), 1u);
    EXPECT_EQ(jobsOf(r, "cxx.pch")[0]->resources.cpus, 2);
    replace("core/jolt.build", "  resources cxx.compile {\n    cpus = 2\n  }\n", "  resources cxx.compile {\n    cpus = 2\n  }\n  resources cxx.pch {\n    cpus = 3\n  }\n");
    r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "cxx.pch")[0]->resources.cpus, 3);
}
