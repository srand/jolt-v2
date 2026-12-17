// End-to-end tests of rule.cxx.tidy (CXX-010): the task lib of the
// Background, checked with the clang-tidy of the configuration's toolchain.
// The machine's gcc is the toolchain, and its clang-tidy is the one beside
// its driver (a directory of links to gcc, g++ and clang-tidy) or the one
// on PATH, which nix-shell provides (shell.nix, host.clang-tidy).
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background's lib, which also builds its library: its checks and its
// compiles share their settings (rule 2).
const char* libBuild = R"(task lib {
  cxx.sources = ["parser.cpp", "lexer.cpp"]
  cxx.headers = ["parser.hpp"]
  cxx.defines = ["LIB_API=1"]
  cxx.std     = "c++23"
  use rule.cxx.library
  use rule.cxx.tidy
}
)";

const char* parserHeader = "#pragma once\nint parse(const char* s);\n";

// lib/parser.cpp: line 12 is "return 1.0 * (n / 2);" when it has its
// bugprone-integer-division warning.
std::string parserSource(bool warning) {
    return std::string("#include \"parser.hpp\"\n\n") + "static int length(const char* s) {\n" + "  int n = 0;\n" + "  while (*s++) ++n;\n" +
           "  return n;\n" + "}\n\n" + "double half(const char* s);\n" + "double half(const char* s) {\n" + "  int n = length(s);\n" +
           (warning ? "  return 1.0 * (n / 2);\n" : "  return n / 2.0;\n") + "}\n\n" + "int parse(const char* s) { return length(s); }\n";
}

// lib/lexer.cpp: line 7 compares a pointer with 0 when asked to.
std::string lexerSource(bool nullCompare) {
    return std::string("#include \"parser.hpp\"\n\n") + "int lex(const char* s);\n" + "int lex(const char* s) {\n" + "  int n = 0;\n" +
           "  const char* p = s;\n" + (nullCompare ? "  if (p == 0) return -1;\n" : "  if (p == nullptr) return -1;\n") +
           "  while (*p++) ++n;\n" + "  return n;\n" + "}\n";
}

class CxxTidyTest : public ::testing::Test {
protected:
    std::string base, ws, cache, tidy;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto found = OnPath("clang-tidy");
        if (!found) GTEST_SKIP() << "no clang-tidy on PATH: rule.cxx.tidy isn't tested (CXX-010); nix-shell provides one";
        tidy = *found;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "tidy-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspace());
        write("build/rules/.keep", "");
        write(".clang-tidy", "Checks: '-*,bugprone-*'\n");
        write("lib/jolt.build", libBuild);
        write("lib/parser.hpp", parserHeader);
        write("lib/parser.cpp", parserSource(false));
        write("lib/lexer.cpp", lexerSource(false));
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    // linux-amd64 names gcc, whose clang-tidy is the one on PATH.
    static std::string workspace(const std::string& more = "") {
        return R"(workspace {
  default_config = linux-amd64
  rules          = "build/rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)" + more;
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    void replace(const std::string& rel, const std::string& from, const std::string& to) {
        std::string s = ReadFile(Join(ws, rel));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), to);
        write(rel, s);
    }

    SessionResult run(std::vector<std::string> requests, bool jobs = true, bool keep_going = false) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.keep_going = keep_going;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& task) {
        for (const auto& i : r.instances) {
            if (i.task == task) return &i;
        }
        return nullptr;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& task, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        if (const InstanceInfo* i = instance(r, task)) {
            for (const auto& j : i->jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static std::vector<std::string> argList(const jolt::dsl::DeclaredJob& j) {
        std::vector<std::string> out;
        for (const auto& a : j.run) {
            std::string s;
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
            out.push_back(s);
        }
        return out;
    }
    static bool has(const jolt::dsl::DeclaredJob& j, const std::string& arg) {
        auto l = argList(j);
        return std::find(l.begin(), l.end(), arg) != l.end();
    }
    static const jolt::dsl::DeclaredJob* jobOf(const std::vector<const jolt::dsl::DeclaredJob*>& js, const std::string& source) {
        for (const auto* j : js) {
            if (auto it = j->fields.find("source"); it != j->fields.end() && it->second.text == source) return j;
        }
        return nullptr;
    }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.started != 0 && j.name.find(" " + kind + " ") != std::string::npos) ++n;
        }
        return n;
    }
    // The commands the build's jobs of a kind ran, from its jolt.log.
    std::vector<std::string> commands(const std::string& kind) const {
        std::string id = ReadFile(Join(ws, ".jolt/log/latest"));
        while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
        const std::string log = ReadFile(Join(ws, ".jolt/log", id, "jolt.log"));
        std::vector<std::string> out;
        for (std::size_t at = 0; (at = log.find("\nrun ", at)) != std::string::npos; ++at) {
            const std::size_t eol = log.find('\n', at + 1);
            if (log.substr(at, eol - at).find(" " + kind + " ") == std::string::npos) continue;
            const std::size_t cmd = log.find("command: ", eol);
            if (cmd == std::string::npos) continue;
            out.push_back(log.substr(cmd + 9, log.find('\n', cmd) - cmd - 9));
        }
        return out;
    }
    std::string artifact(const std::string& config, const std::string& task, const std::string& rel) const {
        return Join(ws, ".jolt/out", config, task, "tidy", rel);
    }
};

// Background, S01, rules 1, 2, 3, 7 and 9.
TEST_F(CxxTidyTest, CXX010_S01_CleanSourcesPassAndAreFoundInTheCacheTheNextTime) {
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "lib", "cxx.tidy");
    ASSERT_EQ(js.size(), 2u);
    for (const char* source : {"lib/parser.cpp", "lib/lexer.cpp"}) {
        const auto* j = jobOf(js, source);
        ASSERT_NE(j, nullptr) << source;
        EXPECT_TRUE(has(*j, "-std=c++23")) << source;
        EXPECT_TRUE(has(*j, "-DLIB_API=1")) << source;
    }
    EXPECT_EQ(ranOfKind(r, "cxx.tidy"), 2u) << printed;
    // The clang-tidy on PATH ran, on the source, with the compile's
    // arguments after "--".
    auto cmds = commands("cxx.tidy");
    ASSERT_EQ(cmds.size(), 2u) << printed;
    for (const auto& c : cmds) {
        EXPECT_TRUE(c.starts_with(tidy + " ")) << c;
        EXPECT_NE(c.find(" -- "), std::string::npos) << c;
        EXPECT_NE(c.find("--header-filter=^"), std::string::npos) << c;
    }
    EXPECT_TRUE(IsRegular(artifact("linux-amd64", "lib", "lib/parser.cpp.tidy"))) << printed;
    EXPECT_TRUE(IsRegular(artifact("linux-amd64", "lib", "lib/lexer.cpp.tidy"))) << printed;
    EXPECT_EQ(ReadFile(artifact("linux-amd64", "lib", "lib/parser.cpp.tidy")), "");

    auto again = run({"lib"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "cxx.tidy"), 0u) << printed;
}

// S02, rule 6.
TEST_F(CxxTidyTest, CXX010_S02_AWarningFailsTheBuildAndNamesTheSource) {
    write("lib/parser.cpp", parserSource(true));
    auto r = run({"lib"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib@linux-amd64"), std::string::npos) << e;
    EXPECT_NE(e.find("clang-tidy reported 1 diagnostic for lib/parser.cpp"), std::string::npos) << e;
    // The failed job's line, then clang-tidy's warning.
    const std::size_t line = printed.find("failed lib@linux-amd64 cxx.tidy lib/parser.cpp.tidy");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find("parser.cpp:12:", line), std::string::npos) << printed;
    EXPECT_NE(printed.find("[bugprone-integer-division]", line), std::string::npos) << printed;
    EXPECT_FALSE(IsRegular(artifact("linux-amd64", "lib", "lib/parser.cpp.tidy")));

    auto again = run({"lib"});
    ASSERT_NE(again.exit_code, 0) << printed;
    EXPECT_GE(ranOfKind(again, "cxx.tidy"), 1u) << printed;
    EXPECT_NE(errors(again).find("1 diagnostic for lib/parser.cpp"), std::string::npos) << errors(again);
}

// S03, rule 8.
TEST_F(CxxTidyTest, CXX010_S03_EditingAClangTidyFileRunsTheChecksAgain) {
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    write(".clang-tidy", "Checks: '-*,bugprone-*,performance-*'\n");
    auto again = run({"lib"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "cxx.tidy"), 2u) << printed;
    // Nothing a compile reads changed.
    EXPECT_EQ(ranOfKind(again, "cxx.compile"), 0u) << printed;
}

// Rule 8: cxx.checks is part of the fingerprint too.
TEST_F(CxxTidyTest, CXX010_ChangingTheChecksRunsTheChecksAgain) {
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    replace("lib/jolt.build", "  use rule.cxx.tidy\n", "  use rule.cxx.tidy\n  cxx.checks = [\"-bugprone-branch-clone\"]\n");
    auto again = run({"lib"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "cxx.tidy"), 2u) << printed;
}

// S04, rule 4.
TEST_F(CxxTidyTest, CXX010_S04_TheNearestClangTidyAppliesNeverOneOutsideTheWorkspace) {
    write("lib/.clang-tidy", "Checks: '-*,modernize-use-nullptr'\n");
    WriteFile(Join(base, ".clang-tidy"), "Checks: '*'\n");
    write("lib/lexer.cpp", lexerSource(true));
    auto r = run({"lib"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("clang-tidy reported 1 diagnostic for lib/lexer.cpp"), std::string::npos) << e;
    EXPECT_EQ(e.find("lib/parser.cpp"), std::string::npos) << e;
    EXPECT_NE(printed.find("[modernize-use-nullptr]"), std::string::npos) << printed;
    // The job read lib/.clang-tidy, not the root's (rule 4).
    auto js = jobs(r, "lib", "cxx.tidy");
    ASSERT_EQ(js.size(), 2u);
    for (const auto* j : js) {
        std::vector<std::string> inputs;
        for (const auto& v : j->inputs) inputs.push_back(v.text);
        EXPECT_NE(std::find(inputs.begin(), inputs.end(), "lib/.clang-tidy"), inputs.end());
        EXPECT_EQ(std::find(inputs.begin(), inputs.end(), ".clang-tidy"), inputs.end());
    }
}

// S05, rule 4.
TEST_F(CxxTidyTest, CXX010_S05_CxxChecksIsAppliedAfterTheFilesChecks) {
    replace("lib/jolt.build", "  use rule.cxx.tidy\n", "  use rule.cxx.tidy\n  cxx.checks = [\"-bugprone-integer-division\"]\n");
    write("lib/parser.cpp", parserSource(true));
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "lib", "cxx.tidy");
    ASSERT_EQ(js.size(), 2u);
    for (const auto* j : js) EXPECT_TRUE(has(*j, "--checks=-bugprone-integer-division"));
}

// S06, rule 5.
TEST_F(CxxTidyTest, CXX010_S06_DiagnosticsInTheWorkspacesHeadersAreReportedOthersArent) {
    const std::string bad = "inline double halve(int n) { return 1.0 * (n / 2); }\n";
    write("lib/parser.hpp", std::string(parserHeader) + bad);
    // zlib's header is in its artifact, which lib's compiles read.
    write("zlib/jolt.build", "task zlib {\n  t = use rule.tree { files = { \"include/zlib.h\" = \"src/zlib.h\" } }\n"
                             "  export headers { incpaths = [t.dir / \"include\"] }\n}\n");
    write("zlib/src/zlib.h", "#pragma once\ninline double zhalve(int n) { return 1.0 * (n / 2); }\n");
    replace("lib/jolt.build", "task lib {\n", "task lib {\n  requires = [zlib]\n\n");
    replace("lib/parser.hpp", "#pragma once\n", "#pragma once\n#include <zlib.h>\n");
    write("lib/lexer.cpp", "int lex(const char* s);\nint lex(const char* s) { return s ? 1 : 0; }\n");
    auto r = run({"lib"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("clang-tidy reported 1 diagnostic for lib/parser.cpp"), std::string::npos) << e;
    EXPECT_EQ(e.find("lib/lexer.cpp"), std::string::npos) << e;
    EXPECT_NE(printed.find("parser.hpp:"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("zlib.h:"), std::string::npos) << printed;
}

// S07, rule 2.
TEST_F(CxxTidyTest, CXX010_S07_AFileBlocksPerFileValueReachesTheCheckOfThatSource) {
    replace("lib/jolt.build", "  use rule.cxx.tidy\n", "  use rule.cxx.tidy\n  file \"lexer.cpp\" { cxx.defines += [\"LEXER=1\"] }\n");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "lib", "cxx.tidy");
    const auto* lexer = jobOf(js, "lib/lexer.cpp");
    const auto* parser = jobOf(js, "lib/parser.cpp");
    ASSERT_TRUE(lexer && parser);
    EXPECT_TRUE(has(*lexer, "-DLEXER=1"));
    EXPECT_FALSE(has(*parser, "-DLEXER=1"));
}

// S08, rules 3 and 9: the gcc toolchain's target and system include
// directories, and the clang-tidy on PATH, as none is beside gcc.
TEST_F(CxxTidyTest, CXX010_S08_WithAGccToolchainClangTidyReadsTheToolchainsHeaders) {
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto cmds = commands("cxx.tidy");
    ASSERT_EQ(cmds.size(), 2u) << printed;
    for (const auto& c : cmds) {
        EXPECT_TRUE(c.starts_with(tidy + " ")) << c;
        const std::size_t dashes = c.find(" -- ");
        ASSERT_NE(dashes, std::string::npos) << c;
        EXPECT_NE(c.find(" --target=", dashes), std::string::npos) << c;
        EXPECT_NE(c.find(" -nostdlibinc", dashes), std::string::npos) << c;
        EXPECT_LT(c.find(" -nostdlibinc", dashes), c.find(" -isystem ", dashes)) << c;
        EXPECT_LT(c.find(" -isystem ", dashes), c.find(" -x c++", dashes)) << c;
    }
}

// Rule 9: the clang-tidy in the directory of the toolchain's C driver goes
// before the one on PATH.
TEST_F(CxxTidyTest, CXX010_TheClangTidyBesideTheDriverIsUsed) {
    auto gcc = OnPath("gcc");
    auto gxx = OnPath("g++");
    if (!gcc || !gxx) GTEST_SKIP() << "no gcc and g++ on PATH";
    const std::string bin = Join(base, "tc", "bin");
    MkdirAll(bin);
    ASSERT_TRUE(Symlink(*gcc, Join(bin, "gcc")));
    ASSERT_TRUE(Symlink(*gxx, Join(bin, "g++")));
    ASSERT_TRUE(Symlink(tidy, Join(bin, "clang-tidy")));
    write("build/rules/toolchains.rules", "toolchain localgcc : gcc {\n  cc  = \"" + Join(bin, "gcc") + "\"\n  cxx = \"" + Join(bin, "g++") + "\"\n}\n");
    replace("jolt.workspace", "  toolchain = \"gcc\"\n", "  toolchain = \"localgcc\"\n");
    replace("lib/jolt.build", "  use rule.cxx.library\n", "");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto cmds = commands("cxx.tidy");
    ASSERT_EQ(cmds.size(), 2u) << printed;
    for (const auto& c : cmds) EXPECT_TRUE(c.starts_with(Join(bin, "clang-tidy") + " ")) << c;
}

// S09, rule 9, DSL-023.
TEST_F(CxxTidyTest, CXX010_S09_AToolchainDefinitionNamesItsClangTidy) {
    const std::string bin = Join(base, "opt", "llvm-19", "bin");
    MkdirAll(bin);
    ASSERT_TRUE(Symlink(tidy, Join(bin, "clang-tidy")));
    write("build/rules/toolchains.rules", "toolchain gcc19 : gcc {\n  clang_tidy = \"" + Join(bin, "clang-tidy") + "\"\n}\n");
    replace("jolt.workspace", "  toolchain = \"gcc\"\n", "  toolchain = \"gcc19\"\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto cmds = commands("cxx.tidy");
    ASSERT_EQ(cmds.size(), 2u) << printed;
    for (const auto& c : cmds) EXPECT_TRUE(c.starts_with(Join(bin, "clang-tidy") + " ")) << c;
    // Replacing it runs the checks again, and no compile (rule 8).
    RemoveAll(Join(bin, "clang-tidy"));
    ASSERT_TRUE(CopyFile(Canonical(tidy), Join(bin, "clang-tidy")));
    ASSERT_TRUE(Chmod(Join(bin, "clang-tidy"), 0755));
    ASSERT_TRUE(AppendFile(Join(bin, "clang-tidy"), std::string(1, '\0')));
    auto again = run({"lib"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "cxx.tidy"), 2u) << printed;
    EXPECT_EQ(ranOfKind(again, "cxx.compile"), 0u) << printed;
}

// S10's SDK: one program as its drivers, which answer -E -v as clang does
// (IDE-002 rule 7), and as its clang-tidy, which reports one diagnostic
// that names it.
const char* fakeSdkProgram = R"(#include <libgen.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    char self[4096];
    snprintf(self, sizeof self, "%s", argv[0]);
    const char* bin = dirname(self);
    if (strstr(argv[0], "clang-tidy")) {
        printf("%s:1:1: warning: checked by the SDK's clang-tidy [sdk-check]\n", argc > 1 ? argv[argc > 3 ? 3 : 1] : "?");
        return 0;
    }
    int e = 0, v = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-E")) e = 1;
        if (!strcmp(argv[i], "-v")) v = 1;
    }
    if (e && v) {
        fprintf(stderr, "clang version 19.1.0\nTarget: x86_64-sdk-linux-gnu\n");
        fprintf(stderr, "#include <...> search starts here:\n %s/../include\nEnd of search list.\n", bin);
    }
    return 0;
}
)";

const char* fakeSdkRules = R"(host sh

rule sdk {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["bin/clang", "bin/clang++", "bin/llvm-ar", "bin/clang-tidy", "include/stdio.h"]
    run     = ["${host.sh}", "-c", "for t in clang clang++ llvm-ar clang-tidy; do gcc -o ${out}/bin/$t \"$0\" || exit 1; done; echo '#pragma once' > ${out}/include/stdio.h", src]
  }
}

# A gcc kind, so that the execution platform's toolchain, which builds
# the SDK, is the machine's gcc.
toolchain llvm : gcc { task = llvm_sdk }
)";

// S10, rule 9, DSL-016: the clang-tidy of the toolchain artifact. The
// scenario's export is of kind clang; here it is gcc, which reads its
// clang_tidy the same way, so that the machine's gcc builds the fake SDK.
TEST_F(CxxTidyTest, CXX010_S10_AToolchainTaskExportsItsClangTidy) {
    if (!OnPath("sh") || !OnPath("gcc")) GTEST_SKIP() << "no sh and gcc on PATH, which build the fake SDK";
    write("jolt.workspace", workspace(R"(config sdk {
  os        = "linux"
  arch      = "amd64"
  toolchain = "llvm"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)"));
    write("build/rules/sdk.rules", fakeSdkRules);
    write("sdk/fake.c", fakeSdkProgram);
    write("sdk/jolt.build", R"(task llvm_sdk {
  use rule.sdk
  sdk.src = "fake.c"

  export toolchain {
    kind       = "gcc"
    cc         = "bin/clang"
    cxx        = "bin/clang++"
    ar         = "bin/llvm-ar"
    clang_tidy = "bin/clang-tidy"
  }
}
)");
    replace("lib/jolt.build", "  use rule.cxx.library\n", "");
    // -k: both checks run, whichever fails first (ENGINE-003).
    auto r = run({"lib@sdk"}, true, true);
    // The SDK's clang-tidy reported its diagnostic for each source.
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("clang-tidy reported 1 diagnostic for lib/parser.cpp"), std::string::npos) << e;
    EXPECT_NE(e.find("clang-tidy reported 1 diagnostic for lib/lexer.cpp"), std::string::npos) << e;
    EXPECT_NE(printed.find("checked by the SDK's clang-tidy [sdk-check]"), std::string::npos) << printed;
    auto cmds = commands("cxx.tidy");
    ASSERT_EQ(cmds.size(), 2u) << printed;
    for (const auto& c : cmds) {
        // The toolchain artifact's, staged in the job's deps/ (at /jolt/deps,
        // or where the stage is in a nested sandbox such as jolt.verify's).
        const std::string exe = c.substr(0, c.find(' '));
        EXPECT_TRUE(exe.ends_with("/bin/clang-tidy")) << c;
        EXPECT_NE(exe.find("/deps/"), std::string::npos) << c;
        EXPECT_NE(c.find(" --target=x86_64-sdk-linux-gnu"), std::string::npos) << c;
    }
}

// A toolchain task whose export toolchain names no clang_tidy (rule 9).
TEST_F(CxxTidyTest, CXX010_S11_AToolchainTaskWithoutAClangTidyIsAnError) {
    write("jolt.workspace", workspace(R"(config sdk {
  os        = "linux"
  arch      = "amd64"
  toolchain = "llvm"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)"));
    write("build/rules/sdk.rules", fakeSdkRules);
    write("sdk/fake.c", fakeSdkProgram);
    write("sdk/jolt.build", "task llvm_sdk {\n  use rule.sdk\n  sdk.src = \"fake.c\"\n\n  export toolchain {\n    kind = \"gcc\"\n"
                            "    cc   = \"bin/clang\"\n    cxx  = \"bin/clang++\"\n    ar   = \"bin/llvm-ar\"\n  }\n}\n");
    replace("lib/jolt.build", "  use rule.cxx.library\n", "");
    auto r = run({"lib@sdk"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the task \"lib\" uses rule.cxx.tidy"), std::string::npos) << e;
    EXPECT_NE(e.find("llvm_sdk"), std::string::npos) << e;
    EXPECT_NE(e.find("names no clang_tidy"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "cxx.tidy"), 0u) << printed;
}

// S11, rule 9: a definition's clang_tidy that doesn't exist.
TEST_F(CxxTidyTest, CXX010_S11_AToolchainWithoutAClangTidyIsAnError) {
    const std::string missing = Join(base, "nowhere", "clang-tidy");
    write("build/rules/toolchains.rules", "toolchain gcc19 : gcc {\n  clang_tidy = \"" + missing + "\"\n}\n");
    replace("jolt.workspace", "  toolchain = \"gcc\"\n", "  toolchain = \"gcc19\"\n");
    auto r = run({"lib"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:1:"), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"lib\" uses rule.cxx.tidy"), std::string::npos) << e;
    EXPECT_NE(e.find("the toolchain \"gcc19\""), std::string::npos) << e;
    EXPECT_NE(e.find(missing), std::string::npos) << e;
    EXPECT_NE(e.find("a toolchain definition sets clang_tidy, and a toolchain task exports it"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "cxx.compile"), 0u) << printed;
    EXPECT_EQ(ranOfKind(r, "cxx.tidy"), 0u) << printed;
}

// S12, rule 10.
TEST_F(CxxTidyTest, CXX010_S12_RuleCxxTidyWithAnMsvcToolchainIsAnError) {
    write("jolt.workspace", workspace(R"(config windows-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
}
)"));
    auto r = run({"lib@windows-msvc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
}

// S13, rule 1. (The scenario writes rule.protobuf.cxx { sources = ... }; the
// rule's param is protos, PROTO-001.)
TEST_F(CxxTidyTest, CXX010_S13_GeneratedAndAssemblySourcesArentChecked) {
    write("lib/jolt.build", std::string(libBuild) + R"(
task proto {
  cxx.sources = ["main.cpp", "start.S"]
  use rule.protobuf.cxx { protos = ["msg.proto"] }
  use rule.cxx.library
  use rule.cxx.tidy
}
)");
    write("lib/main.cpp", "int main() { return 0; }\n");
    write("lib/start.S", ".globl start\nstart:\n");
    write("lib/msg.proto", "syntax = \"proto3\";\nmessage M { int32 x = 1; }\n");
    auto r = run({"proto"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "proto", "cxx.tidy");
    ASSERT_EQ(js.size(), 1u);
    EXPECT_EQ(js[0]->fields.at("source").text, "lib/main.cpp");
}

// Rule 1: a task whose sources give no job.
TEST_F(CxxTidyTest, CXX010_ATaskWithNothingToCheckIsAnError) {
    write("lib/jolt.build", "task lib {\n  cxx.sources = [\"start.S\"]\n  use rule.cxx.tidy\n}\n");
    write("lib/start.S", ".globl start\nstart:\n");
    auto r = run({"lib"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"lib\" uses rule.cxx.tidy, but none of its cxx.sources"), std::string::npos) << e;
}

// CXX-012 S05, rule 3: a header source gets no job; the checks of the
// sources that include it read it.
TEST_F(CxxTidyTest, CXX012_S05_RuleCxxTidyGivesAHeaderSourceNoJob) {
    write("parser/jolt.build", R"(task parser {
  cxx.sources = ["src/parse.cpp", "src/lex.cpp", "src/token.hpp"]
  use rule.cxx.library
  use rule.cxx.tidy
}
)");
    write("parser/src/token.hpp", "#pragma once\nconstexpr int token = 1;\n");
    write("parser/src/parse.cpp", "#include \"token.hpp\"\nint parse();\nint parse() { return token; }\n");
    write("parser/src/lex.cpp", "#include \"token.hpp\"\nint lex();\nint lex() { return token + 1; }\n");
    auto r = run({"parser"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "parser", "cxx.tidy");
    ASSERT_EQ(js.size(), 2u);
    EXPECT_NE(jobOf(js, "parser/src/parse.cpp"), nullptr);
    EXPECT_NE(jobOf(js, "parser/src/lex.cpp"), nullptr);
    EXPECT_EQ(ranOfKind(r, "cxx.tidy"), 2u) << printed;
}

// CXX-012 rule 3: a task whose sources are all header sources gets CXX-010
// rule 1's error.
TEST_F(CxxTidyTest, CXX012_ATaskOfOnlyHeaderSourcesHasNothingToCheck) {
    write("lib/jolt.build", "task lib {\n  cxx.sources = [\"parser.hpp\"]\n  use rule.cxx.tidy\n}\n");
    auto r = run({"lib"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"lib\" uses rule.cxx.tidy, but none of its cxx.sources"), std::string::npos) << e;
    EXPECT_NE(e.find("header sources"), std::string::npos) << e;
}

// S14, rule 10.
TEST_F(CxxTidyTest, CXX010_S14_RuleCxxTidyWithCxxModulesIsAnError) {
    replace("lib/jolt.build", "  cxx.std     = \"c++23\"\n", "  cxx.std     = \"c++23\"\n  cxx.modules = true\n");
    auto r = run({"lib"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
    EXPECT_NE(e.find("cxx.modules"), std::string::npos) << e;
}

// S15, rule 11: no cxx.tidy job reads a compile's output.
TEST_F(CxxTidyTest, CXX010_S15_TheChecksDontWaitForTheCompiles) {
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::vector<std::string> compiles;
    for (const auto* j : jobs(r, "lib", "cxx.compile")) compiles.push_back(j->id);
    ASSERT_EQ(compiles.size(), 2u);
    for (const auto* j : jobs(r, "lib", "cxx.tidy")) {
        for (const auto& v : j->inputs) EXPECT_EQ(std::find(compiles.begin(), compiles.end(), v.producer), compiles.end()) << v.text;
        for (const auto& [name, v] : j->fields) EXPECT_EQ(std::find(compiles.begin(), compiles.end(), v.producer), compiles.end()) << name;
    }
}

}  // namespace

// S18, rule 6: clang-tidy's summary lines, which count the warnings it
// hides in the toolchain's headers too, aren't shown.
TEST_F(CxxTidyTest, CXX010_S18_ClangTidysSummaryLinesArentShown) {
    write("lib/parser.cpp",
          "#include <algorithm>\n#include <functional>\n#include <map>\n#include <memory>\n#include <string>\n#include <vector>\n"
          "int Parse(const std::string& s) {\n"
          "  std::map<std::string, std::vector<int>> m;\n"
          "  m[s].push_back(1);\n"
          "  auto p = std::make_unique<int>(static_cast<int>(m.size()));\n"
          "  return *p;\n"
          "}\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, "cxx.tidy"), 2u) << printed;
    EXPECT_EQ(printed.find("generated."), std::string::npos) << printed;
    EXPECT_EQ(printed.find("Suppressed "), std::string::npos) << printed;
}
