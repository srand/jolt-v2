// End-to-end tests of cxx.split_debug and cxx.compress_debug (CXX-015)
// with the configuration's gcc, and the clang on PATH where there is one:
// the test program reads the ELF files the builds leave in .jolt/out, in
// place of readelf. The msvc scenario (S07) is in msvc_test.cpp, macOS's
// (S08) at the argument level in tests/cxx/split_debug_test.cpp.
#include "acceptance/elf.hpp"
#include "acceptance/gcc_sdk.hpp"
#include "cxx/splitdebug.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of CXX-015, with the configurations of its scenarios.
const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}

config release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.release_debug_info
  use preset.cxx.split_debug
}

config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}
)";

const char* buildText = R"(task core {
  use rule.cxx.library
  cxx.sources = ["core/core.cpp"]
  cxx.headers = ["core/core.h"]
  cxx.shared  = true
  export headers { incpaths = ["core"] }
}

task app {
  use rule.cxx.executable
  requires    = [core]
  cxx.sources = ["app/main.cpp"]
}
)";

class SplitDebugTest : public WorkspaceTest {
protected:
    void SetUp() override {
        makeWorkspace("split-debug-");
        workspace(ws);
    }

    static void workspace(const std::string& dir) {
        WriteFile(Join(dir, "jolt.workspace"), OfThisMachine(workspaceText));
        WriteFile(Join(dir, "build/rules/system.rules"), "syslib googletest { libs = [\"gtest\"] }\n");
        WriteFile(Join(dir, "jolt.build"), buildText);
        WriteFile(Join(dir, "core/core.h"), "#pragma once\nint core();\n");
        WriteFile(Join(dir, "core/core.cpp"), "#include \"core.h\"\nint core() { return 42; }\n");
        WriteFile(Join(dir, "app/main.cpp"), "#include \"core.h\"\nint main() { return core() == 42 ? 0 : 1; }\n");
    }
    void replace(const std::string& file, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, file));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(file, s);
    }
    // Sets cxx.split_debug = true (and more) on the task whose body starts
    // with "task <name> {\n".
    void set(const std::string& task, const std::string& lines) { replace("jolt.build", "task " + task + " {\n", "task " + task + " {\n" + lines); }

    std::optional<bool> audit;  // as jolt build --audit and --no-audit
    SessionResult run(std::vector<std::string> requests, const std::string& at = "", const std::string& in = "") {
        printed.clear();
        SessionOptions o;
        o.cwd = at.empty() ? ws : at;
        o.cache_dir = in.empty() ? cache : in;
        o.requests = std::move(requests);
        o.run_jobs = true;
        o.audit = audit;
        o.stage_after = std::chrono::hours(1);
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    // The jobs of kind of the instance that ran.
    static std::size_t ranOf(const SessionResult& r, const std::string& instance, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(instance + " " + kind + " ")) ++n;
        }
        return n;
    }
    static std::size_t ranAny(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.started != 0) ++n;
        }
        return n;
    }
    std::string out(const std::string& config, const std::string& task, const std::string& artifact, const std::string& at = "") const {
        return Join(at.empty() ? ws : at, ".jolt/out", config, task, artifact);
    }

    // The checks of rule 4 on a split ELF file: the stripped file in bin
    // (or shared) has no .debug_info and a .gnu_debuglink naming
    // <name>.debug, which the debug directory holds with its debug
    // sections, and a copy at .build-id/<xx>/<rest>.debug by the build ID
    // that both files have.
    void expectSplit(const std::string& stripped, const std::string& debugDir, const std::string& name) {
        SCOPED_TRACE(name);
        const std::string s = ReadFile(stripped);
        ASSERT_FALSE(s.empty()) << stripped;
        EXPECT_FALSE(HasSection(s, ".debug_info")) << stripped;
        EXPECT_EQ(DebugLink(s), name + ".debug");
        const std::string d = ReadFile(Join(debugDir, name + ".debug"));
        ASSERT_FALSE(d.empty()) << Join(debugDir, name + ".debug");
        EXPECT_TRUE(HasSection(d, ".debug_info"));
        EXPECT_FALSE(HasSection(d, ".text"));  // only the debug information
        auto id = jolt::cxx::ElfBuildId(s);
        ASSERT_TRUE(id) << stripped << " has no build ID";
        EXPECT_EQ(id->size(), 40u) << *id;  // sha1
        EXPECT_EQ(jolt::cxx::ElfBuildId(d), id);
        auto rel = jolt::cxx::BuildIdPath(*id);
        ASSERT_TRUE(rel);
        EXPECT_EQ(ReadFile(Join(debugDir, ".build-id", *rel)), d) << *rel;
    }
    // Whether the toolchain's objcopy on PATH compresses with zstd, as the
    // split helper finds it does.
    static std::optional<bool> zstdOf(const std::string& objcopy) {
        auto exe = OnPath(objcopy);
        if (!exe) return std::nullopt;
        jolt::ident::OutputOptions o;
        auto help = jolt::ident::Output({*exe, "--help"}, o);
        if (!help) return std::nullopt;
        return jolt::cxx::ObjcopySupportsZstd(*help);
    }
    static bool runs(const std::string& p) { return jolt::ident::Output({p}).has_value(); }
};

}  // namespace

TEST_F(SplitDebugTest, CXX015_S01_PresetCxxSplitDebugStripsTheProgramAndKeepsItsDebugInformation) {
    if (OnMacOS) GTEST_SKIP() << "ELF files: a dSYM is made there, by Apple's clang (rules 4 and 6)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"app@release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectSplit(Join(out("release", "app", "bin"), "app"), out("release", "app", "debug"), "app");
    // The shared library beside it is split too: the preset is the
    // configuration's (rules 3 and 10).
    expectSplit(Join(out("release", "app", "lib"), "libcore.so"), out("release", "app", "debug"), "libcore.so");
    EXPECT_TRUE(runs(Join(out("release", "app", "bin"), "app"))) << printed;
}

TEST_F(SplitDebugTest, CXX015_S02_TheStrippedProgramRunsAndIsTestedAsBefore) {
    if (OnMacOS) GTEST_SKIP() << "ELF files: a dSYM is made there, by Apple's clang (rules 4 and 6)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/main.cpp", "#include <gtest/gtest.h>\n#include \"core.h\"\nTEST(Core, Answer) { EXPECT_EQ(core(), 42); }\n"
                          "int main(int argc, char** argv) {\n  ::testing::InitGoogleTest(&argc, argv);\n  return RUN_ALL_TESTS();\n}\n");
    replace("jolt.build", "  requires    = [core]\n  cxx.sources = [\"app/main.cpp\"]\n}\n",
            "  requires        = [core, syslib.googletest]\n  cxx.sources     = [\"app/main.cpp\"]\n  cxx.split_debug = true\n}\n\n"
            "task tests {\n  requires = [app]\n  use rule.googletest.run\n}\n");
    set("core", "  cxx.split_debug = true\n");
    auto r = run({"tests", "app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The program it ran is the stripped one, with the stripped library.
    expectSplit(Join(out("linux-amd64-gcc", "app", "bin"), "app"), out("linux-amd64-gcc", "app", "debug"), "app");
    const std::string lib = ReadFile(Join(out("linux-amd64-gcc", "app", "lib"), "libcore.so"));
    EXPECT_FALSE(HasSection(lib, ".debug_info"));
    EXPECT_EQ(DebugLink(lib), "libcore.so.debug");
    const std::string report = ReadFile(Join(out("linux-amd64-gcc", "tests", "report"), "app.xml"));
    EXPECT_NE(report.find("name=\"Answer\""), std::string::npos) << report;
    EXPECT_NE(report.find("failures=\"0\""), std::string::npos) << report;
}

TEST_F(SplitDebugTest, CXX015_S03_AnExecutablesDebugArtifactHoldsItsSharedLibrariesDebugInformation) {
    if (OnMacOS) GTEST_SKIP() << "ELF files: a dSYM is made there, by Apple's clang (rules 4 and 6)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    set("core", "  cxx.split_debug = true\n");
    set("app", "  cxx.split_debug = true\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string debug = out("linux-amd64-gcc", "app", "debug");
    expectSplit(Join(out("linux-amd64-gcc", "app", "bin"), "app"), debug, "app");
    expectSplit(Join(out("linux-amd64-gcc", "app", "lib"), "libcore.so"), debug, "libcore.so");
    // Exactly those: app.debug, libcore.so.debug and one .build-id entry each.
    auto files = WalkTree(debug);
    std::erase_if(files, [&](const std::string& f) { return !IsRegular(Join(debug, f)); });
    EXPECT_EQ(files.size(), 4u) << ::testing::PrintToString(files);
    EXPECT_TRUE(runs(Join(out("linux-amd64-gcc", "app", "bin"), "app"))) << printed;
}

TEST_F(SplitDebugTest, CXX015_S04_AStaticLibraryIgnoresSplitDebug) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("jolt.build", "task util {\n  use rule.cxx.library\n  cxx.sources     = [\"util/util.c\"]\n  cxx.split_debug = true\n}\n");
    write("util/util.c", "int util(int x) { return x + 1; }\n");
    auto r = run({"util"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string archive = ReadFile(Join(out("linux-amd64-gcc", "util", "archive"), "libutil.a"));
    ASSERT_FALSE(archive.empty());
    EXPECT_FALSE(DebugSections(archive).empty()) << "libutil.a has no debug information";
    EXPECT_FALSE(Exists(out("linux-amd64-gcc", "util", "debug")));
}

TEST_F(SplitDebugTest, CXX015_S05_WithoutDebugInformationThereIsNothingToSplit) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"app/main.cpp\"]\n  cxx.split_debug = true\n"
                        "  cxx.debug_info  = false\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The link ran no objcopy: one command, no split step and no build ID.
    bool found = false;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind != "cxx.link") continue;
            found = true;
            EXPECT_TRUE(j.steps.empty());
            for (const auto& a : j.run) {
                for (const auto& seg : a.segments) {
                    EXPECT_NE(seg.text, jolt::cxx::SplitHelperPlaceholder);
                    EXPECT_EQ(seg.text.find("build-id"), std::string::npos) << seg.text;
                }
            }
        }
    }
    EXPECT_TRUE(found);
    EXPECT_FALSE(Exists(out("linux-amd64-gcc", "app", "debug")));
    EXPECT_TRUE(Exists(Join(out("linux-amd64-gcc", "app", "bin"), "app")));
}

TEST_F(SplitDebugTest, CXX015_S06_DebugSectionsAreCompressedWithZstdUnlessCompressDebugIsFalse) {
    if (OnMacOS) GTEST_SKIP() << "ELF files: a dSYM is made there, by Apple's clang (rules 4 and 6)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"app/main.cpp\"]\n  cxx.split_debug = true\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    const std::string debug = Join(out("linux-amd64-gcc", "app", "debug"), "app.debug");
    // The default: zstd where the toolchain's objcopy supports it, and
    // uncompressed, with no error, where it doesn't (rule 8).
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto zstd = zstdOf("objcopy");
    if (zstd) {
        EXPECT_EQ(SectionCompression(ReadFile(debug), ".debug_info"), *zstd ? 2 : 0);
    }
    // With compress_debug = false, uncompressed.
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources        = [\"app/main.cpp\"]\n  cxx.split_debug    = true\n"
                        "  cxx.compress_debug = false\n}\n");
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOf(r, "app@linux-amd64-gcc", "cxx.link"), 1u) << printed;
    EXPECT_EQ(ranOf(r, "app@linux-amd64-gcc", "cxx.compile"), 0u) << printed;
    EXPECT_EQ(SectionCompression(ReadFile(debug), ".debug_info"), 0);
    // With clang's llvm-objcopy, where it supports zstd: compressed.
    if (!OnPath("clang++") || !OnPath("clang") || !zstdOf("llvm-objcopy").value_or(false)) {
        GTEST_SKIP() << "no clang and llvm-objcopy with zstd on PATH: zstd compression isn't checked with clang";
    }
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"app/main.cpp\"]\n  cxx.split_debug = true\n}\n");
    r = run({"app@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string clangDebug = ReadFile(Join(out("linux-amd64-clang", "app", "debug"), "app.debug"));
    EXPECT_EQ(SectionCompression(clangDebug, ".debug_info"), 2);
    expectSplit(Join(out("linux-amd64-clang", "app", "bin"), "app"), out("linux-amd64-clang", "app", "debug"), "app");
}

TEST_F(SplitDebugTest, CXX015_S09_SplitFilesAreByteIdenticalInAnotherWorkspace) {
    if (OnMacOS) GTEST_SKIP() << "ELF files: a dSYM is made there, by Apple's clang (rules 4 and 6)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    set("core", "  cxx.split_debug = true\n");
    set("app", "  cxx.split_debug = true\n");
    const std::string other = Join(base, "srv", "ci", "build-42", "ws"), otherCache = Join(base, "cache2");
    workspace(other);
    WriteFile(Join(other, "jolt.build"), ReadFile(Join(ws, "jolt.build")));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"app"}, other, otherCache);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* f : {"bin/app", "lib/libcore.so", "debug/app.debug", "debug/libcore.so.debug"}) {
        const std::string a = ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/app", f)), b = ReadFile(Join(other, ".jolt/out/linux-amd64-gcc/app", f));
        ASSERT_FALSE(a.empty()) << f;
        EXPECT_TRUE(a == b) << f << " differs";
        EXPECT_EQ(a.find(ws), std::string::npos) << f << " names the workspace";
    }
}

TEST_F(SplitDebugTest, CXX015_S10_TurningOnSplitDebugRelinksWithoutRecompiling) {
    if (OnMacOS) GTEST_SKIP() << "ELF files: a dSYM is made there, by Apple's clang (rules 4 and 6)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    set("app", "  cxx.split_debug = true\n");
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOf(again, "app@linux-amd64-gcc", "cxx.link"), 1u) << printed;
    EXPECT_EQ(ranOf(again, "app@linux-amd64-gcc", "cxx.compile"), 0u) << printed;
    EXPECT_EQ(ranOf(again, "core@linux-amd64-gcc", "cxx.compile"), 0u) << printed;
    EXPECT_EQ(ranOf(again, "core@linux-amd64-gcc", "cxx.link"), 0u) << printed;
    // compress_debug changes only the link again (rule 12).
    replace("jolt.build", "  cxx.split_debug = true\n", "  cxx.split_debug    = true\n  cxx.compress_debug = false\n");
    again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOf(again, "app@linux-amd64-gcc", "cxx.link"), 1u) << printed;
    EXPECT_EQ(ranOf(again, "app@linux-amd64-gcc", "cxx.compile"), 0u) << printed;
}

// Rule 1: with split_debug = false, compress_debug changes nothing.
TEST_F(SplitDebugTest, CXX015_CompressDebugWithoutSplitDebugChangesNothing) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_FALSE(Exists(out("linux-amd64-gcc", "app", "debug")));
    set("app", "  cxx.compress_debug = false\n");
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranAny(again), 0u) << printed;
}

// The fake SDK of S11: its programs are C programs that the machine's gcc
// builds, and it exports no objcopy.
namespace {
const char* fakeSdkRules = R"(host sh

rule sdk {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["bin/cc", "bin/c++", "bin/ar"]
    run     = ["${host.sh}", "-c", "for t in cc c++ ar; do gcc -o ${out}/bin/$t \"$0\" || exit 1; done", src]
  }
}

toolchain cross : gcc { task = sdk }
)";
}  // namespace

TEST_F(SplitDebugTest, CXX015_S11_AToolchainFromATaskWithoutObjcopyCantSplit) {
    keepConfigs();
    write("jolt.workspace", std::string(workspaceText) + R"(
config cross-config {
  os        = "linux"
  arch      = "amd64"
  toolchain = "cross"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
    write("build/rules/sdk.rules", fakeSdkRules);
    write("sdk/fake.c", "int main(void) { return 0; }\n");
    write("sdk/jolt.build", "task sdk {\n  use rule.sdk\n  sdk.src = \"fake.c\"\n\n  export toolchain {\n    kind = \"gcc\"\n    cc   = \"bin/cc\"\n"
                            "    cxx  = \"bin/c++\"\n    ar   = \"bin/ar\"\n  }\n}\n");
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"app/main.cpp\"]\n  cxx.split_debug = true\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    auto r = run({"app@cross-config"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* name : {"\"cross\"", "objcopy", "\"app\""}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    // Before any job of app ran.
    EXPECT_EQ(ranOf(r, "app@cross-config", "cxx.compile"), 0u) << printed;
    EXPECT_EQ(ranOf(r, "app@cross-config", "cxx.link"), 0u) << printed;
}

// Rule 9, DSL-016 rule 12: a toolchain from a task splits with the objcopy
// its export names, which the machine that runs the link resolves in the
// staged toolchain artifact (TaskToolchain.objcopy). The SDK is the real
// one of gcc_sdk.hpp, with its own objcopy.
TEST_F(SplitDebugTest, CXX015_AToolchainFromATaskSplitsWithTheObjcopyItsExportNames) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    namespace gccsdk = jolt::testing::gccsdk;
    std::string unavailable;
    gccsdk::LayOut(Join(ws, "sdk/files"), Join(base, "vendor"), Join(base, "vendor-cache"), unavailable);
    if (!unavailable.empty()) GTEST_SKIP() << unavailable;
    ASSERT_FALSE(HasFatalFailure());
    write("jolt.workspace", std::string(workspaceText) + gccsdk::configText);
    write("build/rules/toolchains.rules", "toolchain sdk : gcc { task = gcc_sdk }\n");
    write("sdk/jolt.build", gccsdk::sdkBuild("", true));
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"app/main.cpp\"]\n  cxx.split_debug = true\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    auto r = run({"app@linux-amd64-sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectSplit(Join(out("linux-amd64-sdk", "app", "bin"), "app"), out("linux-amd64-sdk", "app", "debug"), "app");
    // The link's command names the objcopy by its placeholder, not by a
    // path of the SDK's artifact.
    bool found = false;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind != "cxx.link") continue;
            for (const auto& a : j.run) {
                for (const auto& seg : a.segments) {
                    found |= seg.kind == jolt::dsl::Segment::Kind::placeholder && seg.text == jolt::cxx::ObjcopyPlaceholder;
                    EXPECT_EQ(seg.text.find("tree/bin/objcopy"), std::string::npos) << seg.text;
                }
            }
        }
    }
    EXPECT_TRUE(found);
}

// Rule 15: a configuration that uses preset.release_debug_info and
// preset.cxx.split_debug builds optimized programs with debug information
// split off (S01); preset.release_debug_info alone doesn't split.
TEST_F(SplitDebugTest, CXX015_PresetReleaseDebugInfoAloneDoesntSplit) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    replace("jolt.workspace", "  use preset.release_debug_info\n  use preset.cxx.split_debug\n", "  use preset.release_debug_info\n");
    auto r = run({"app@release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string app = ReadFile(Join(out("release", "app", "bin"), "app"));
    // On macOS it is in the objects, by whose paths the program names it.
    EXPECT_TRUE(OnMacOS ? HasDebugSymbols(app) : HasSection(app, ".debug_info"));
    EXPECT_EQ(DebugLink(app), "");
    EXPECT_FALSE(Exists(out("release", "app", "debug")));
}

// Rule 6: the dSYM bundle has the debug information and the program's UUID;
// the program keeps its symbols, runs, and is the same in another workspace.
TEST_F(SplitDebugTest, CXX015_S08_OnMacosTheDebugInformationIsADsymBundle) {
    if (!OnMacOS) GTEST_SKIP() << "macOS only";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!OnPath("clang++") || !OnPath("clang")) GTEST_SKIP() << "clang++ or clang isn't on PATH";
    // dsymutil looks for an application's bundle around the program, in every
    // directory above it, which an audit reports (docs/macos-port.md).
    audit = false;
    set("core", "  cxx.split_debug = true\n");
    set("app", "  cxx.split_debug = true\n");
    const std::string other = Join(base, "srv", "ws"), otherCache = Join(base, "cache2");
    workspace(other);
    WriteFile(Join(other, "jolt.build"), ReadFile(Join(ws, "jolt.build")));
    auto r = run({"app@linux-amd64-clang"}, other, otherCache);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"app@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& [artifact, name] : std::vector<std::pair<std::string, std::string>>{{"bin", "app"}, {"lib", "libcore.dylib"}}) {
        SCOPED_TRACE(name);
        const std::string program = ReadFile(Join(out("linux-amd64-clang", "app", artifact), name));
        ASSERT_FALSE(program.empty());
        const std::string dwarf = name + ".dSYM/Contents/Resources/DWARF/" + name;
        const std::string bundle = ReadFile(Join(out("linux-amd64-clang", "app", "debug"), dwarf));
        ASSERT_FALSE(bundle.empty());
        EXPECT_FALSE(DebugSections(bundle).empty());
        EXPECT_FALSE(MachOUuid(program).empty());
        EXPECT_EQ(MachOUuid(bundle), MachOUuid(program));
        EXPECT_TRUE(DebugSections(program).empty());
        EXPECT_FALSE(HasDebugSymbols(program));
        EXPECT_NE(program.find(name == "app" ? "_main" : "core"), std::string::npos) << "its symbol table names its functions";
        EXPECT_TRUE(ReadFile(Join(out("linux-amd64-clang", "app", artifact, other), name)) == program) << "the same in another workspace";
        EXPECT_TRUE(ReadFile(Join(out("linux-amd64-clang", "app", "debug", other), dwarf)) == bundle) << "the same in another workspace";
    }
    EXPECT_TRUE(runs(Join(out("linux-amd64-clang", "app", "bin"), "app"))) << printed;
}
