// End-to-end tests of a toolchain and environment variables that a task
// provides (DSL-016).
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// A fake compiler, archiver and linker: it writes its name, its arguments,
// the outputs it was given and its environment to its output (-o, or the
// archive after rcsD), and an empty dependency file for -MF.
const char* fakeDriver = R"(#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VERSION "1"

int main(int argc, char** argv) {
    const char* out = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[i + 1];
        if (!strncmp(argv[i], "-fprofile-note=", 15)) {
            FILE* n = fopen(argv[i] + 15, "w");
            if (n) fclose(n);
        }
        if (!strcmp(argv[i], "-MF") && i + 1 < argc) {
            FILE* d = fopen(argv[i + 1], "w");
            if (d) fclose(d);
        }
    }
    if (!out && argc > 2 && !strcmp(argv[1], "rcsD")) out = argv[2];
    if (!out) return 0;
    FILE* f = fopen(out, "w");
    if (!f) return 1;
    fprintf(f, "FAKE %s VERSION %s", basename(argv[0]), VERSION);
    for (int i = 1; i < argc; i++) fprintf(f, " %s", argv[i]);
    const char* path = getenv("PATH");
    const char* pkg = getenv("PKG_CONFIG_SYSROOT_DIR");
    fprintf(f, "\nPATH=%s\nPKG_CONFIG_SYSROOT_DIR=%s\n", path ? path : "", pkg ? pkg : "");
    for (int i = 1; i < argc; i++) {
        size_t n = strlen(argv[i]);
        if (n > 2 && !strcmp(argv[i] + n - 2, ".o") && argv[i] != out) {
            FILE* in = fopen(argv[i], "r");
            if (!in) continue;
            char buf[4096];
            size_t k;
            fprintf(f, "INPUT %s\n", basename(argv[i]));
            while ((k = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, k, f);
            fclose(in);
        }
    }
    fclose(f);
    return 0;
}
)";

// A job that "unpacks the SDK": it builds the fake drivers with the
// machine's gcc, and writes a file into the sysroot.
const char* sdkRules = R"(host sh

rule sdk {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["sdk/bin/aarch64-poky-linux-gcc", "sdk/bin/aarch64-poky-linux-g++", "sdk/bin/aarch64-poky-linux-ar", "sdk/sysroots/cortexa53-poky-linux/version.txt"]
    run     = ["${host.sh}", "-c", "for t in gcc g++ ar; do gcc -o ${out}/sdk/bin/aarch64-poky-linux-$t \"$0\" || exit 1; done; echo 1 > ${out}/sdk/sysroots/cortexa53-poky-linux/version.txt", src]
  }
}
)";

const char* sdkBuild = R"(task poky_sdk {
  use rule.sdk
  sdk.src = "fake.c"

  export toolchain {
    kind    = "gcc"
    cc      = "sdk/bin/aarch64-poky-linux-gcc"
    cxx     = "sdk/bin/aarch64-poky-linux-g++"
    ar      = "sdk/bin/aarch64-poky-linux-ar"
    sysroot = "sdk/sysroots/cortexa53-poky-linux"
  }
  export env {
    PATH                  += ["${root}/sdk/bin"]
    PKG_CONFIG_SYSROOT_DIR = "${root}/sdk/sysroots/cortexa53-poky-linux"
  }
}
)";

class ToolchainTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "toolchain-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        workspace("gcc");
        write("rules/sdk.rules", sdkRules);
        write("sdk/jolt.build", sdkBuild);
        write("sdk/fake.c", fakeDriver);
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [poky_sdk]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "int main() { return 0; }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }

    // The configuration yocto-arm64 names the toolchain poky, of the given
    // kind, which the task poky_sdk provides (DSL-023).
    void workspace(const std::string& kind) {
        write("jolt.workspace", R"(workspace {
  default_config = yocto-arm64
  rules          = "rules"
}

config yocto-arm64 {
  os        = "linux"
  arch      = "arm64"
  toolchain = "poky"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
        write("rules/toolchains.rules", "toolchain poky : " + kind + " { task = poky_sdk }\n");
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    static std::string read(const std::string& p) {
        return ReadFile(p);
    }
    SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string app() { return read(Join(ws, ".jolt/out/yocto-arm64/app/bin/app")); }
};

}  // namespace

TEST_F(ToolchainTest, DSL016_S01_CompilesInTheConfigurationUseTheTasksToolchain) {
    auto r = run({"app@yocto-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string bin = app();
    // The link ran the task's g++, with the staged sysroot, on the object
    // that the task's g++ compiled, also with the sysroot.
    EXPECT_TRUE(bin.starts_with("FAKE aarch64-poky-linux-g++ VERSION 1 --sysroot=")) << bin;
    EXPECT_NE(bin.find("/sdk/sysroots/cortexa53-poky-linux -"), std::string::npos) << bin;
    auto input = bin.find("INPUT main.cpp.o\nFAKE aarch64-poky-linux-g++ VERSION 1 --sysroot=");
    EXPECT_NE(input, std::string::npos) << bin;
    EXPECT_NE(bin.find(" -c ", input), std::string::npos) << bin;
}

TEST_F(ToolchainTest, DSL016_S02_TheToolchainTaskIsBuiltForTheExecutionPlatform) {
    auto r = run({"app@yocto-arm64"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    bool found = false;
    for (const auto& i : r.instances) {
        if (i.name == "poky_sdk@yocto-arm64.exec") found = true;
    }
    EXPECT_TRUE(found) << "no instance of poky_sdk in the execution configuration";
}

TEST_F(ToolchainTest, DSL016_S04_ANewSdkChangesTheToolchainIdentity) {
    ASSERT_EQ(run({"app@yocto-arm64"}).exit_code, 0) << printed;
    std::string driver = fakeDriver;
    driver.replace(driver.find("#define VERSION \"1\""), 19, "#define VERSION \"2\"");
    write("sdk/fake.c", driver);
    auto r = run({"app@yocto-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded app@yocto-arm64 cxx.compile main.cpp.o"), std::string::npos) << printed;
    EXPECT_TRUE(app().starts_with("FAKE aarch64-poky-linux-g++ VERSION 2")) << app();
}

TEST_F(ToolchainTest, DSL016_S05_ExportedEnvironmentVariablesReachDependentJobsTransitively) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  requires    = [poky_sdk]\n  cxx.sources = [\"lib.cpp\"]\n}\n");
    write("lib/lib.cpp", "int lib() { return 0; }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = run({"app@yocto-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string bin = app();
    // The link of app: its PATH starts with the staged sdk/bin of poky_sdk.
    auto path = bin.find("\nPATH=");
    ASSERT_NE(path, std::string::npos) << bin;
    std::string line = bin.substr(path + 6, bin.find('\n', path + 1) - path - 6);
    auto colon = line.find(':');
    // The configuration's toolchain task, built for the execution platform,
    // comes first (DSL-016).
    EXPECT_TRUE(line.substr(0, colon).ends_with("/poky_sdk/env/sdk/bin")) << line;
    auto pkg = bin.find("\nPKG_CONFIG_SYSROOT_DIR=");
    ASSERT_NE(pkg, std::string::npos);
    std::string value = bin.substr(pkg + 24, bin.find('\n', pkg + 1) - pkg - 24);
    EXPECT_TRUE(value.ends_with("/poky_sdk/env/sdk/sysroots/cortexa53-poky-linux")) << value;
}

TEST_F(ToolchainTest, DSL016_S06_ConflictingExportedValuesAreAnError) {
    write("other/jolt.build", "task other {\n  export env { PKG_CONFIG_SYSROOT_DIR = \"/other\" }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [poky_sdk, other]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = run({"app@yocto-arm64"}, false);
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("PKG_CONFIG_SYSROOT_DIR"), std::string::npos) << e;
    EXPECT_NE(e.find("\"poky_sdk@yocto-arm64"), std::string::npos) << e;
    EXPECT_NE(e.find("\"other@yocto-arm64\""), std::string::npos) << e;
}

TEST_F(ToolchainTest, DSL016_S07_ExportingAVariableTheSandboxSetsIsAnError) {
    write("sdk/jolt.build", R"(task poky_sdk {
  use rule.sdk
  sdk.src = "fake.c"

  export toolchain {
    kind = "gcc"
    cc   = "sdk/bin/aarch64-poky-linux-gcc"
    cxx  = "sdk/bin/aarch64-poky-linux-g++"
    ar   = "sdk/bin/aarch64-poky-linux-ar"
  }
  export env {
    PATH += ["${root}/sdk/bin"]
    HOME  = "/home/sdk"
  }
}
)");
    auto r = run({"poky_sdk@yocto-arm64"}, false);
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("sdk/jolt.build:13:"), std::string::npos) << e;
    EXPECT_NE(e.find("HOME is set by the sandbox"), std::string::npos) << e;
}

TEST_F(ToolchainTest, DSL016_S08_AToolchainOfTheWrongKindIsAnError) {
    workspace("clang");
    auto r = run({"app@yocto-arm64"}, false);
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"yocto-arm64\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"poky_sdk\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"poky\", a clang toolchain"), std::string::npos) << e;
    EXPECT_NE(e.find("gcc toolchain"), std::string::npos) << e;
}

TEST_F(ToolchainTest, DSL023_S03_AToolchainProvidedByATask) {
    // The toolchain poky is defined with task = poky_sdk; the compiles of
    // app run the drivers that poky_sdk exports.
    auto r = run({"app@yocto-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string bin = app();
    auto input = bin.find("INPUT main.cpp.o\nFAKE aarch64-poky-linux-g++ VERSION 1 --sysroot=");
    EXPECT_NE(input, std::string::npos) << bin;
    EXPECT_NE(bin.find(" -c ", input), std::string::npos) << bin;
}

TEST_F(ToolchainTest, DSL023_AToolchainTaskThatDoesntExistIsAnErrorNamingTheDefinition) {
    write("rules/toolchains.rules", "toolchain poky : gcc { task = no-such-sdk }\n");
    auto r = run({"app@yocto-arm64"}, false);
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("rules/toolchains.rules:1:1: the toolchain \"poky\" of the configuration \"yocto-arm64\" has task = no-such-sdk"),
              std::string::npos)
        << e;
}

TEST_F(ToolchainTest, DSL016_AMissingFieldIsAnErrorNamingItAndTheTask) {
    write("sdk/jolt.build", R"(task poky_sdk {
  use rule.sdk
  sdk.src = "fake.c"

  export toolchain {
    kind = "gcc"
    cc   = "sdk/bin/aarch64-poky-linux-gcc"
    cxx  = "sdk/bin/aarch64-poky-linux-g++"
  }
}
)");
    auto r = run({"app@yocto-arm64"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the export toolchain of the task \"poky_sdk\" has no ar"), std::string::npos) << errors(r);
}

TEST_F(ToolchainTest, DSL016_S09_TheConfigurationsToolchainTaskExportsItsEnvironmentToEveryJob) {
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = run({"app@yocto-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string bin = app();
    auto path = bin.find("\nPATH=");
    ASSERT_NE(path, std::string::npos) << bin;
    std::string line = bin.substr(path + 6, bin.find('\n', path + 1) - path - 6);
    EXPECT_TRUE(line.substr(0, line.find(':')).ends_with("/poky_sdk/env/sdk/bin")) << line;
    // Built once, for the execution platform.
    std::vector<std::string> sdks;
    for (const auto& i : r.instances) {
        if (i.task == "poky_sdk") sdks.push_back(i.name);
    }
    EXPECT_EQ(sdks, std::vector<std::string>{"poky_sdk@yocto-arm64.exec"});
}

TEST_F(ToolchainTest, CXX004_TheSysrootIsInTheDeclaredCommand) {
    auto r = run({"app@yocto-arm64"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& i : r.instances) {
        if (i.task != "app") continue;
        for (const auto& j : i.jobs) {
            ASSERT_GE(j.run.size(), 2u);
            EXPECT_EQ(j.run[1].String(), "\"--sysroot=${toolchain.sysroot}\"") << j.kind;
        }
    }
}

TEST_F(ToolchainTest, DSL016_TwoJobsWithTheSameOutputUnderRootAreAnError) {
    write("rules/twice.rules", R"(rule twice {
  job {
    outputs = ["bin/tool"]
    run     = ["a"]
  }
  job {
    outputs = ["bin/tool"]
    run     = ["b"]
  }
}
)");
    write("tools/jolt.build", "task tools {\n  use rule.twice\n  export env { PATH += [\"${root}/bin\"] }\n}\n");
    auto r = run({"tools"}, false);
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("both output \"bin/tool\""), std::string::npos) << e;
    EXPECT_NE(e.find("twice#0"), std::string::npos) << e;
    EXPECT_NE(e.find("twice#1"), std::string::npos) << e;
}

// ---- COVERAGE-001 rule 4: the coverage tools of a toolchain from a task

class ToolchainCoverageTest : public ToolchainTest {
protected:
    void SetUp() override {
        ToolchainTest::SetUp();
        if (IsSkipped()) return;
        write("jolt.workspace", R"(workspace {
  default_config = yocto-arm64
  rules          = "rules"
}

config yocto-arm64-cov {
  os        = "linux"
  arch      = "arm64"
  toolchain = "poky"
  use preset.coverage
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
        write("jolt.build", "preset coverage {\n  cxx.coverage = true\n}\n");
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [poky_sdk]\n  cxx.sources = [\"main.cpp\"]\n}\n\n"
                                "task unittests {\n  requires = [app]\n  use rule.googletest.run\n}\n");
    }
    // The SDK with gcov too, which its export toolchain names.
    void withGcov() {
        std::string rules = sdkRules, build = sdkBuild;
        rules.replace(rules.find("\"sdk/bin/aarch64-poky-linux-ar\""), 31, "\"sdk/bin/aarch64-poky-linux-ar\", \"sdk/bin/aarch64-poky-linux-gcov\"");
        rules.replace(rules.find("for t in gcc g++ ar;"), 20, "for t in gcc g++ ar gcov;");
        build.replace(build.find("    sysroot = "), 0, "    gcov    = \"sdk/bin/aarch64-poky-linux-gcov\"\n");
        write("rules/sdk.rules", rules);
        write("sdk/jolt.build", build);
    }
};

TEST_F(ToolchainCoverageTest, COVERAGE001_ATaskToolchainWithoutGcovFailsTheTestJobNamingIt) {
    auto r = run({"unittests@yocto-arm64-cov"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"the toolchain \"poky\" has no coverage tools", "the export toolchain of the task \"poky_sdk", "names no gcov"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(ToolchainCoverageTest, COVERAGE001_ATaskToolchainsGcovIsTheOneTheTestJobRuns) {
    withGcov();
    auto r = run({"unittests@yocto-arm64-cov"});
    // The fake program doesn't run, but the job has its coverage tool: the
    // task's gcov, a path of its outputs in the command.
    const std::string e = errors(r);
    EXPECT_EQ(e.find("has no coverage tools"), std::string::npos) << e;
    EXPECT_NE(e.find("unittests"), std::string::npos) << e << printed;
}
