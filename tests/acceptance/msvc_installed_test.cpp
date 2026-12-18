// End-to-end tests of an installed msvc found with vswhere (CXX-009): a
// workspace whose configurations build for Windows on Linux (exec linux)
// with the builtin msvc or a toolchain based on it, against a fake machine
// (ident/msvc_fake.hpp) whose cl.exe, lib.exe and link.exe are the test
// program: a compile writes its command line to its object, an archive
// its own and its objects' to the library. What only a real Windows with
// Visual Studio proves is listed in docs/windows-port.md.
#include "engine/session.hpp"
#include "ident/msvc_fake.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = windows-amd64-msvc
  rules          = "rules"
}

config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}

config windows-arm64-msvc {
  os        = "windows"
  arch      = "arm64"
  toolchain = "msvc"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}

config windows-amd64-msvc2019 {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc2019"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}

config windows-amd64-msvc1438 {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc1438"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

std::string shown(const jolt::dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

class MsvcInstalledTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::optional<FakeMsvc> fake;
    std::string vs2022, vs2019;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "msvc-installed-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        fake.emplace(Join(base, "machine"));
        WriteFile(Join(ws, "jolt.workspace"), workspaceText);
        // S06: the cl of the 14.38.33130 tools of the 2022 Build Tools.
        const std::string cl1438 = Join(base, "machine", "Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC/14.38.33130/bin/Hostx64/x64/cl.exe");
        WriteFile(Join(ws, "rules/toolchains.rules"),
                  "toolchain msvc2019 : msvc { version = \"19.29\" }\n\ntoolchain msvc1438 : msvc { cl = \"" + cl1438 + "\" }\n");
        WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"lib.c\"]\n}\n");
        WriteFile(Join(ws, "lib/lib.c"), "int lib_answer(void) { return 42; }\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    // The machine of S01: Visual Studio 2022 Build Tools (cl.exe
    // 19.42.34436) and Visual Studio 2019 (19.29.30154), both with the x64
    // tools, and the Windows SDK 10.0.22621.0.
    void machineOfS01() {
        fake->InstallVswhere();
        vs2019 = fake->Install("Microsoft Visual Studio/2019/Community", "14.29.30133", "19.29.30154");
        vs2022 = fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
        fake->Sdk("10.0.22621.0");
    }

    SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.msvc_machine = fake->Machine();
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> fingerprints(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.insert(out.end(), i.fingerprints.begin(), i.fingerprints.end());
        return out;
    }
    static bool compiled(const SessionResult& r) {
        return std::any_of(r.jobs.begin(), r.jobs.end(), [](const JobInfo& j) { return j.kind == "cxx.compile"; });
    }
    // The library lib's archive, built in config: what the fake lib.exe
    // wrote, with the fake cl.exe's object.
    std::string library(const std::string& config) {
        const std::string dir = Join(ws, ".jolt/out", config, "lib");
        for (const auto& rel : WalkTree(dir)) {
            if (rel.ends_with(".lib") && IsRegular(Join(dir, rel))) return ReadFile(Join(dir, rel));
        }
        return {};
    }
    // The fake cl.exe's command line, one argument a line, as the object
    // in the archive holds it.
    static std::vector<std::string> compileLines(const std::string& archive) {
        std::vector<std::string> lines;
        std::size_t k = 0;
        bool in = false;
        while (k < archive.size()) {
            std::size_t nl = archive.find('\n', k);
            if (nl == std::string::npos) nl = archive.size();
            std::string line = archive.substr(k, nl - k);
            k = nl + 1;
            if (line.ends_with("/cl.exe")) in = true;
            if (in) lines.push_back(line);
        }
        return lines;
    }
    void expectCompiledWith(const std::string& archive, const std::string& installation, const std::string& tools) {
        auto lines = compileLines(archive);
        ASSERT_FALSE(lines.empty()) << archive;
        const std::string msvc = Join(installation, "VC/Tools/MSVC", tools);
        EXPECT_EQ(lines[0], Join(msvc, "bin/Hostx64/x64/cl.exe"));
        const std::string inc = Join(fake->Kits(), "Include/10.0.22621.0");
        std::vector<std::string> want{"/I" + Join(msvc, "include")};
        for (const char* d : {"ucrt", "um", "shared", "winrt", "cppwinrt"}) want.push_back("/I" + Join(inc, d));
        auto at = std::search(lines.begin(), lines.end(), want.begin(), want.end());
        EXPECT_NE(at, lines.end()) << archive;
    }
};

}  // namespace

TEST_F(MsvcInstalledTest, CXX009_ACompileAndALinkNameTheInstalledMsvcsDirectories) {
    // The commands, as evaluated: the directories stand for the machine's,
    // on the command line (CXX-004 rule 10).
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.c\"]\n}\n");
    WriteFile(Join(ws, "app/main.c"), "int main(void) { return 0; }\n");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    bool compile = false, link = false;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            std::vector<std::string> args;
            for (const auto& a : j.run) args.push_back(shown(a));
            if (j.kind == "cxx.compile") {
                compile = true;
                EXPECT_NE(std::find(args.begin(), args.end(), "${toolchain.msvc_includes}"), args.end());
                EXPECT_EQ(args[0], "${toolchain.cl}");
            }
            if (j.kind == "cxx.link") {
                link = true;
                EXPECT_NE(std::find(args.begin(), args.end(), "${toolchain.msvc_libpaths}"), args.end());
            }
        }
    }
    EXPECT_TRUE(compile);
    EXPECT_TRUE(link);
}

TEST_F(MsvcInstalledTest, CXX009_S01_TheBuiltinMsvcIsTheNewestInstallation) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    JOLT_SKIP_LINUX_WORKSPACE();
    machineOfS01();
    auto r = run({"lib@windows-amd64-msvc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectCompiledWith(library("windows-amd64-msvc"), vs2022, "14.42.34433");
    // The archive ran the same installation's lib.exe.
    EXPECT_TRUE(library("windows-amd64-msvc").starts_with(Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64/x64/lib.exe") + "\n"))
        << library("windows-amd64-msvc");
}

TEST_F(MsvcInstalledTest, CXX009_S02_AToolchainDefinitionsVersionPicksAnOlderInstallation) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    JOLT_SKIP_LINUX_WORKSPACE();
    machineOfS01();
    auto r = run({"lib@windows-amd64-msvc2019"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectCompiledWith(library("windows-amd64-msvc2019"), vs2019, "14.29.30133");
}

TEST_F(MsvcInstalledTest, CXX009_S03_NoInstallationFailsTheBuildBeforeItStarts) {
    // No vswhere.exe.
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    fake->Sdk("10.0.22621.0");
    auto r = run({"lib@windows-amd64-msvc"});
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;  // before the build starts
    const std::string e = errors(r);
    EXPECT_NE(e.find("the msvc toolchain \"msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find("vswhere.exe"), std::string::npos) << e;
    EXPECT_NE(e.find("\"Desktop development with C++\""), std::string::npos) << e;
    EXPECT_NE(e.find("a task can provide an msvc toolchain"), std::string::npos) << e;
    EXPECT_FALSE(compiled(r)) << printed;
}

TEST_F(MsvcInstalledTest, CXX009_S04_AnInstallationWithoutTheTargetsToolsFailsTheBuild) {
    machineOfS01();
    auto r = run({"lib@windows-arm64-msvc"});
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the msvc toolchain \"msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find("Hostx64\\arm64"), std::string::npos) << e;
    EXPECT_FALSE(compiled(r)) << printed;
}

TEST_F(MsvcInstalledTest, CXX009_AVersionNoInstallationHasFailsTheBuildBeforeItStarts) {
    fake->InstallVswhere();
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    fake->Sdk("10.0.22621.0");
    auto r = run({"lib@windows-amd64-msvc2019"});
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"msvc2019\""), std::string::npos) << e;
    EXPECT_NE(e.find("version 19.29"), std::string::npos) << e;
    EXPECT_NE(e.find("19.42.34436"), std::string::npos) << e;
    EXPECT_FALSE(compiled(r)) << printed;
}

TEST_F(MsvcInstalledTest, CXX009_S06_ADefinitionsClPicksTheMsvcVersionItBelongsTo) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    JOLT_SKIP_LINUX_WORKSPACE();
    machineOfS01();
    // The 2022 Build Tools also hold the 14.38.33130 tools, not their
    // default.
    fake->InstallTools(vs2022, "14.38.33130", "19.38.33141");
    auto r = run({"lib@windows-amd64-msvc1438"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectCompiledWith(library("windows-amd64-msvc1438"), vs2022, "14.38.33130");
    // The archive is made by the lib.exe beside that cl.exe.
    EXPECT_TRUE(library("windows-amd64-msvc1438").starts_with(Join(vs2022, "VC/Tools/MSVC/14.38.33130/bin/Hostx64/x64/lib.exe") + "\n"))
        << library("windows-amd64-msvc1438");
}

TEST_F(MsvcInstalledTest, CXX009_S07_ASecondBuildReusesTheKeptDiscovery) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    JOLT_SKIP_LINUX_WORKSPACE();
    machineOfS01();
    auto first = run({"lib@windows-amd64-msvc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_TRUE(fake->VswhereRan());
    fake->ForgetRuns();
    auto second = run({"lib@windows-amd64-msvc"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    // Neither vswhere.exe nor any cl.exe ran to discover the toolchain.
    EXPECT_FALSE(fake->VswhereRan());
    EXPECT_EQ(fake->ClRuns(), 0u);
    // The compiles' fingerprints are those of the first build.
    EXPECT_FALSE(fingerprints(first).empty());
    EXPECT_EQ(fingerprints(second), fingerprints(first));
    EXPECT_FALSE(compiled(second)) << printed;
}

TEST_F(MsvcInstalledTest, CXX009_S08_AnUpdatedInstallationIsDiscoveredAgain) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    JOLT_SKIP_LINUX_WORKSPACE();
    machineOfS01();
    auto first = run({"lib@windows-amd64-msvc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // The Visual Studio Installer updates the Build Tools to tools whose
    // cl.exe reports 19.43.34808.
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    fake->InstallTools(vs2022, "14.43.34808", "19.43.34808");
    fake->SetDefaultTools(vs2022, "14.43.34808");
    WriteFile(Join(fake->Instances(), "1", "state.json"), "{\"updated\": true}\n");
    fake->ForgetRuns();
    auto r = run({"lib@windows-amd64-msvc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(fake->VswhereRan());
    expectCompiledWith(library("windows-amd64-msvc"), vs2022, "14.43.34808");
}
