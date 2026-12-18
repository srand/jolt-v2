// End-to-end tests of Windows resources, version information and manifests
// (CXX-017) with go++'s MinGW-w64 GCC for the configuration
// windows-amd64-gcc, built on linux/amd64: windres compiles the scripts, and
// the test program reads the resource directory of the .exe and .dll the
// builds leave in .jolt/out (tests/acceptance/pe.hpp). The builds skip
// without x86_64-w64-mingw32-gcc on PATH, which the Nix shell has with
// JOLT_WINDOWS=1 (shell.nix); the evaluation errors run everywhere. llvm-rc
// with an msvc toolchain from a task (S08) is in msvc_test.cpp.
#include "acceptance/pe.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of CXX-017, and the configuration linux-amd64-gcc of S09
// and S10.
const char* workspaceText = R"(workspace {
  default_config = windows-amd64-gcc
  rules          = "rules"
}

config windows-amd64-gcc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "mingw"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

const char* toolchainsText = R"(toolchain mingw : gcc {
  cc  = "x86_64-w64-mingw32-gcc"
  cxx = "x86_64-w64-mingw32-g++"
}
)";

const char* appBuild = R"(task app {
  use rule.cxx.executable
  cxx.sources    = ["main.cpp"]
  cxx.headers    = ["resource.h"]
  cxx.resources  = ["app.rc"]
  cxx.candidates = ["app.ico"]
}
)";

// An .ico file of one 1x1 32-bit image whose pixel is rgba.
std::string icon(std::uint32_t rgba) {
    auto le = [](std::string& s, std::uint64_t v, int n) {
        for (int k = 0; k < n; ++k) s += static_cast<char>(v >> (8 * k) & 0xff);
    };
    std::string dib;
    le(dib, 40, 4);  // BITMAPINFOHEADER
    le(dib, 1, 4);
    le(dib, 2, 4);  // twice the height: the image and its mask
    le(dib, 1, 2);
    le(dib, 32, 2);
    for (int k = 0; k < 6; ++k) le(dib, 0, 4);
    le(dib, rgba, 4);
    le(dib, 0, 4);  // the mask's row
    std::string ico;
    le(ico, 0, 2);
    le(ico, 1, 2);
    le(ico, 1, 2);
    ico += std::string{1, 1, 0, 0};
    le(ico, 1, 2);
    le(ico, 32, 2);
    le(ico, dib.size(), 4);
    le(ico, 22, 4);
    return ico + dib;
}

const std::uint32_t rtIcon = 3, rtGroupIcon = 14, rtVersion = 16, rtManifest = 24;

class WindowsResourcesTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "resources-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        workspace(ws);
    }
    void TearDown() override {
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }
    static void workspace(const std::string& dir) {
        WriteFile(Join(dir, "jolt.workspace"), workspaceText);
        WriteFile(Join(dir, "rules/toolchains.rules"), toolchainsText);
        WriteFile(Join(dir, "app/jolt.build"), appBuild);
        WriteFile(Join(dir, "app/main.cpp"), "#include \"resource.h\"\nint main() { return IDI_APP == 101 ? 0 : 1; }\n");
        WriteFile(Join(dir, "app/resource.h"), "#define IDI_APP 101\n");
        WriteFile(Join(dir, "app/app.rc"), "#include \"resource.h\"\nIDI_APP ICON \"app.ico\"\n");
        WriteFile(Join(dir, "app/app.ico"), icon(0xff336699));
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void replace(const std::string& file, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, file));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(file, s);
    }
    // Adds lines to the body of app, in a block of their own, which jolt
    // fmt aligns by itself.
    void set(const std::string& lines) { replace("app/jolt.build", "task app {\n", "task app {\n" + lines + "\n"); }

    // Whether MinGW's gcc is there to build with; the reason it isn't.
    static std::optional<std::string> noMingw() {
        if (auto why = jolt::sandbox::Unavailable()) return why;
        if (!OnPath("x86_64-w64-mingw32-gcc")) return std::string("x86_64-w64-mingw32-gcc isn't on PATH: run the tests in JOLT_WINDOWS=1 nix-shell");
        return std::nullopt;
    }

    SessionResult run(std::vector<std::string> requests, bool jobs = true, const std::string& at = "", const std::string& in = "") {
        printed.clear();
        SessionOptions o;
        o.cwd = at.empty() ? ws : at;
        o.cache_dir = in.empty() ? cache : in;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        o.stage_after = std::chrono::hours(1);
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The jobs of kind of the instance that ran.
    static std::size_t ranOf(const SessionResult& r, const std::string& instance, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(instance + " " + kind + " ")) ++n;
        }
        return n;
    }
    static const jolt::dsl::DeclaredJob* job(const SessionResult& r, const std::string& task, const std::string& kind) {
        for (const auto& i : r.instances) {
            if (i.task != task) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) return &j;
            }
        }
        return nullptr;
    }
    static std::size_t jobsOf(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) n += j.kind == kind;
        }
        return n;
    }
    std::string program(const std::string& task, const std::string& file, const std::string& at = "") const {
        return ReadFile(Join(at.empty() ? ws : at, ".jolt/out/windows-amd64-gcc", task, file));
    }
    // A file the cache holds by name, a job's output: its only copy.
    static std::string cached(const std::string& cacheDir, const std::string& name) {
        std::vector<std::string> found;
        for (const auto& rel : WalkTree(cacheDir)) {
            if (Base(rel) == name && IsRegular(Join(cacheDir, rel))) found.push_back(ReadFile(Join(cacheDir, rel)));
        }
        EXPECT_EQ(found.size(), 1u) << name;
        return found.empty() ? std::string() : found.front();
    }
    static std::vector<PeResource> ofType(const std::vector<PeResource>& all, std::uint32_t type) {
        std::vector<PeResource> out;
        for (const auto& r : all) {
            if (r.type == type) out.push_back(r);
        }
        return out;
    }
};

}  // namespace

TEST_F(WindowsResourcesTest, CXX017_S01_AResourceScriptIsCompiledByWindresAndLinkedIn) {
    if (auto why = noMingw()) GTEST_SKIP() << *why;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* res = job(r, "app", "cxx.resource");
    ASSERT_NE(res, nullptr);
    EXPECT_EQ(res->outputs, std::vector<std::string>{"app.rc.o"});
    // windres -O coff, and the link gets the object right after the
    // task's objects.
    std::vector<std::string> args;
    for (const auto& a : res->run) {
        std::string s;
        for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::placeholder ? "${" + seg.text + "}" : seg.text;
        args.push_back(s);
    }
    EXPECT_EQ(args.front(), "${toolchain.rc}");
    auto o = std::find(args.begin(), args.end(), "-O");
    ASSERT_NE(o, args.end());
    ASSERT_NE(o + 1, args.end());
    EXPECT_EQ(*(o + 1), "coff");
    const auto* link = job(r, "app", "cxx.link");
    ASSERT_NE(link, nullptr);
    std::vector<std::string> objects;
    for (const auto& o : link->fields.at("objects").items) objects.push_back(o.text);
    ASSERT_EQ(objects.size(), 2u);
    EXPECT_EQ(objects[0], "main.cpp.o");
    EXPECT_EQ(objects[1], "app.rc.o");
    // The icon IDI_APP (101) with the bytes of app.ico.
    auto all = PeResources(program("app", "bin/app.exe"));
    auto groups = ofType(all, rtGroupIcon);
    ASSERT_EQ(groups.size(), 1u);
    EXPECT_EQ(groups[0].id, 101u);
    auto icons = ofType(all, rtIcon);
    ASSERT_EQ(icons.size(), 1u);
    EXPECT_EQ(icons[0].data, IconImages(icon(0xff336699)).at(0));
}

TEST_F(WindowsResourcesTest, CXX017_S02_ChangingAReferencedIconRebuildsTheResource) {
    if (auto why = noMingw()) GTEST_SKIP() << *why;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    write("app/app.ico", icon(0xff00ff00));
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.resource"), 1u) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.link"), 1u) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.compile"), 0u) << printed;
    auto icons = ofType(PeResources(program("app", "bin/app.exe")), rtIcon);
    ASSERT_EQ(icons.size(), 1u);
    EXPECT_EQ(icons[0].data, IconImages(icon(0xff00ff00)).at(0));
    // Changing resource.h, a header of the task, runs it again too.
    write("app/resource.h", "#define IDI_APP 101\n#define UNUSED 1\n");
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.resource"), 1u) << printed;
}

TEST_F(WindowsResourcesTest, CXX017_S03_AReferencedFileOutsideCandidatesIsntReadable) {
    if (auto why = noMingw()) GTEST_SKIP() << *why;
    replace("app/jolt.build", "  cxx.candidates = [\"app.ico\"]\n", "  cxx.candidates = []\n");
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE((errors(r) + printed).find("app.ico"), std::string::npos) << errors(r) << printed;
    EXPECT_NE((errors(r) + printed).find("windres"), std::string::npos) << errors(r) << printed;
}

TEST_F(WindowsResourcesTest, CXX017_S04_VersionInformationFromParams) {
    if (auto why = noMingw()) GTEST_SKIP() << *why;
    set("  cxx.version      = \"2.5.1\"\n  cxx.version_info = { \"CompanyName\" = \"Acme AB\", \"FileDescription\" = \"Acme app\", \"LegalCopyright\" = "
        "\"© 2026 Ångström \\\"q\\\" \\\\ x\" }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto versions = ofType(PeResources(program("app", "bin/app.exe")), rtVersion);
    ASSERT_EQ(versions.size(), 1u);
    EXPECT_EQ(versions[0].id, 1u);
    auto v = ParseVersionInfo(versions[0].data);
    ASSERT_TRUE(v);
    EXPECT_EQ(v->file_ms, 0x00020005u);
    EXPECT_EQ(v->file_ls, 0x00010000u);
    EXPECT_EQ(v->product_ms, 0x00020005u);
    EXPECT_EQ(v->product_ls, 0x00010000u);
    EXPECT_EQ(v->type, 1u);  // VFT_APP
    EXPECT_EQ(v->os, 0x40004u);
    EXPECT_EQ(v->flags_mask, 0x3Fu);
    EXPECT_EQ(v->flags, 0u);
    const std::map<std::string, std::string> want = {{"CompanyName", "Acme AB"},
                                                     {"FileDescription", "Acme app"},
                                                     {"FileVersion", "2.5.1"},
                                                     {"LegalCopyright", "© 2026 Ångström \"q\" \\ x"},
                                                     {"ProductVersion", "2.5.1"}};
    EXPECT_EQ(v->strings["040904B0"], want);
    EXPECT_EQ(v->translation, (std::vector<std::uint16_t>{0x0409, 1200}));
    // The generated job's object is linked last, after the script's.
    const auto* link = job(r, "app", "cxx.link");
    ASSERT_NE(link, nullptr);
    std::vector<std::string> objects;
    for (const auto& o : link->fields.at("objects").items) objects.push_back(o.text);
    EXPECT_EQ(objects, (std::vector<std::string>{"main.cpp.o", "app.rc.o", "jolt-resources.rc.o"}));
    // Rule 12: changing the version runs the generated job and the link,
    // not the compiles or the script's job.
    replace("app/jolt.build", "\"2.5.1\"", "\"2.6\"");
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.resource"), 1u) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.link"), 1u) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.compile"), 0u) << printed;
    v = ParseVersionInfo(ofType(PeResources(program("app", "bin/app.exe")), rtVersion).at(0).data);
    ASSERT_TRUE(v);
    EXPECT_EQ(v->file_ms, 0x00020006u);
    EXPECT_EQ(v->file_ls, 0u);
    EXPECT_EQ(v->strings["040904B0"]["FileVersion"], "2.6");
}

TEST_F(WindowsResourcesTest, CXX017_S05_AnInvalidVersionIsAnError) {
    set("  cxx.version = \"1.70000\"\n");
    auto r = run({"app"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* name : {"\"app\"", "cxx.version", "\"1.70000\""}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    // Where the task sets it.
    EXPECT_NE(e.find("app/jolt.build:2:"), std::string::npos) << e;
    for (const char* bad : {"1.2.3.4.5", "1..2", "", "1.x", "-1", "65536"}) {
        if (std::string(bad).empty()) continue;
        replace("app/jolt.build", "\"1.70000\"", std::string("\"") + bad + "\"");
        r = run({"app"}, false);
        EXPECT_NE(r.exit_code, 0) << bad;
        replace("app/jolt.build", std::string("\"") + bad + "\"", "\"1.70000\"");
    }
}

TEST_F(WindowsResourcesTest, CXX017_S06_AnUnknownVersionInfoKeyIsAnError) {
    set("  cxx.version      = \"1.0\"\n  cxx.version_info = { \"CompanyNmae\" = \"Acme AB\" }\n");
    auto r = run({"app"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* name : {"\"app\"", "\"CompanyNmae\"", "Comments, CompanyName, FileDescription, FileVersion, InternalName, LegalCopyright, "
                                                          "LegalTrademarks, OriginalFilename, PrivateBuild, ProductName, ProductVersion, SpecialBuild"}) {
        EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    }
}

TEST_F(WindowsResourcesTest, CXX017_S07_AManifestIsEmbeddedInADllAsResource2) {
    if (auto why = noMingw()) GTEST_SKIP() << *why;
    const std::string manifest =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\n"
        "  <assemblyIdentity name=\"Acme.Core\" version=\"1.0.0.0\" type=\"win32\"/>\n</assembly>\n";
    write("core/jolt.build", "task core {\n  use rule.cxx.library\n  cxx.sources  = [\"core.cpp\"]\n  cxx.shared   = true\n  cxx.manifest = \"core.manifest\"\n}\n");
    write("core/core.cpp", "int core() { return 42; }\n");
    write("core/core.manifest", manifest);
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto manifests = ofType(PeResources(program("core", "shared/core.dll")), rtManifest);
    ASSERT_EQ(manifests.size(), 1u);
    EXPECT_EQ(manifests[0].id, 2u);
    EXPECT_EQ(manifests[0].data, manifest);
    // An executable's is resource 1, and the manifest counts by content.
    set("  cxx.manifest = \"app.manifest\"\n");
    write("app/app.manifest", manifest);
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    manifests = ofType(PeResources(program("app", "bin/app.exe")), rtManifest);
    ASSERT_EQ(manifests.size(), 1u);
    EXPECT_EQ(manifests[0].id, 1u);
    write("app/app.manifest", manifest + "<!-- changed -->\n");
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOf(r, "app@windows-amd64-gcc", "cxx.resource"), 1u) << printed;
    EXPECT_EQ(ofType(PeResources(program("app", "bin/app.exe")), rtManifest).at(0).data, manifest + "<!-- changed -->\n");
    // A manifest that doesn't exist fails the build (DSL-002 rule 9).
    replace("app/jolt.build", "\"app.manifest\"", "\"missing.manifest\"");
    r = run({"app"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE((errors(r) + printed).find("missing.manifest"), std::string::npos) << errors(r) << printed;
}

// Rule 2: a static library can't have resources or a manifest; its
// version is ignored.
TEST_F(WindowsResourcesTest, CXX017_AStaticLibraryCantHaveResources) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources   = [\"lib.cpp\"]\n  cxx.resources = [\"lib.rc\"]\n}\n");
    write("lib/lib.cpp", "int lib() { return 1; }\n");
    write("lib/lib.rc", "\n");
    auto r = run({"lib"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    for (const char* name : {"\"lib\"", "cxx.resources", "static library"}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"lib.cpp\"]\n  cxx.manifest = \"lib.manifest\"\n}\n");
    write("lib/lib.manifest", "<assembly/>\n");
    r = run({"lib"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    e = errors(r);
    for (const char* name : {"\"lib\"", "cxx.manifest", "static library"}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"lib.cpp\"]\n  cxx.version = \"1.2\"\n}\n");
    r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "cxx.resource"), 0u);
}

TEST_F(WindowsResourcesTest, CXX017_S09_ResourcesOnLinuxAreAnError) {
    auto r = run({"app@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* name : {"\"app\"", "cxx.resources", "\"linux-amd64-gcc\""}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    // Where the task sets it.
    EXPECT_NE(e.find("app/jolt.build:5:"), std::string::npos) << e;
    // So is a manifest.
    replace("app/jolt.build", "  cxx.resources  = [\"app.rc\"]\n", "  cxx.manifest   = \"app.manifest\"\n");
    write("app/app.manifest", "<assembly/>\n");
    r = run({"app@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    for (const char* name : {"\"app\"", "cxx.manifest", "\"linux-amd64-gcc\""}) EXPECT_NE(errors(r).find(name), std::string::npos) << name << "\n" << errors(r);
}

TEST_F(WindowsResourcesTest, CXX017_S10_AVersionOnLinuxIsIgnored) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("tool/jolt.build", "task tool {\n  use rule.cxx.executable\n  cxx.sources      = [\"main.cpp\"]\n  cxx.version      = \"2.5.1\"\n"
                             "  cxx.version_info = { \"Unknown\" = \"x\" }\n}\n");
    write("tool/main.cpp", "int main() { return 0; }\n");
    auto r = run({"tool@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "cxx.resource"), 0u);
}

TEST_F(WindowsResourcesTest, CXX017_S11_ResourcesAreByteIdenticalInAnotherWorkspace) {
    if (auto why = noMingw()) GTEST_SKIP() << *why;
    set("  cxx.version = \"2.5.1\"\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string other = Join(base, "srv", "ci", "build-42", "ws");
    workspace(other);
    WriteFile(Join(other, "app/jolt.build"), ReadFile(Join(ws, "app/jolt.build")));
    const std::string otherCache = Join(base, "cache2");
    auto r2 = run({"app"}, true, other, otherCache);
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << printed;
    for (const char* name : {"app.rc.o", "jolt-resources.rc.o"}) {
        const std::string a = cached(cache, name);
        EXPECT_FALSE(a.empty()) << name;
        EXPECT_EQ(a, cached(otherCache, name)) << name;
    }
    const std::string exe = program("app", "bin/app.exe");
    EXPECT_FALSE(exe.empty());
    EXPECT_EQ(exe, program("app", "bin/app.exe", other));
}

// Rule 10: a toolchain from a task that exports no rc fails before any
// job runs, naming the toolchain, the program and the task.
TEST_F(WindowsResourcesTest, CXX017_AToolchainFromATaskWithoutRcFails) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("rules/toolchains.rules", std::string(toolchainsText) + R"(host sh

rule sdk {
  use host.sh
  job {
    outputs = ["bin/cc", "bin/c++", "bin/ar"]
    run     = ["${host.sh}", "-c", "for t in cc c++ ar; do printf '#!/bin/sh\nexit 1\n' > ${out}/bin/$t; chmod +x ${out}/bin/$t; done"]
  }
}

toolchain cross : gcc { task = sdk }
)");
    write("jolt.workspace", std::string(workspaceText) + R"(
config cross-config {
  os        = "windows"
  arch      = "amd64"
  toolchain = "cross"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
    write("sdk/jolt.build", "task sdk {\n  use rule.sdk\n\n  export toolchain {\n    kind = \"gcc\"\n    cc   = \"bin/cc\"\n    cxx  = \"bin/c++\"\n"
                            "    ar   = \"bin/ar\"\n  }\n}\n");
    auto r = run({"app@cross-config"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* name : {"\"cross\"", "rc", "windres", "\"app\""}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    EXPECT_EQ(ranOf(r, "app@cross-config", "cxx.compile"), 0u) << printed;
}
