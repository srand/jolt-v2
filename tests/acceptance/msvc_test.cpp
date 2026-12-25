// End-to-end tests of the msvc toolchain from a task (DSL-016, CXX-004): on
// Linux, LLVM's clang-cl, lld-link and llvm-lib with the msvc CRT and the
// Windows SDK that xwin downloads (shell.nix's JOLT_TEST_XWIN), laid out by
// the toolchain task's tree job, build C and C++ programs and a static
// library for windows-amd64 in configurations whose execution platform is
// linux/amd64. The tests that only evaluate use a toolchain task of
// placeholder files and run everywhere; those that run the toolchain skip
// without clang-cl, lld-link and llvm-lib on PATH or JOLT_TEST_XWIN.
#include "acceptance/pe.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The argument as a command shows it: text, ${placeholder} and paths.
std::string shown(const jolt::dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

std::vector<std::string> shownRun(const jolt::dsl::DeclaredJob& j) {
    std::vector<std::string> out;
    for (const auto& a : j.run) out.push_back(shown(a));
    return out;
}

// Whether want appears in have in order, not necessarily next to each other.
bool inOrder(const std::vector<std::string>& have, const std::vector<std::string>& want) {
    std::size_t k = 0;
    for (const auto& h : have) {
        if (k < want.size() && h == want[k]) ++k;
    }
    return k == want.size();
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
    return s;
}

std::uint32_t le32(const std::string& b, std::size_t at) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(b[at])) | static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 1])) << 8 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 2])) << 16 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 3])) << 24;
}

// The machine type of a PE image (an .exe or .dll), or of a COFF object;
// 0 if it is neither.
std::uint32_t peMachine(const std::string& b) {
    if (b.size() >= 0x40 && b.starts_with("MZ")) {
        std::uint32_t pe = le32(b, 0x3c);
        if (pe + 6 > b.size() || b.compare(pe, 4, std::string("PE\0\0", 4)) != 0) return 0;
        return le32(b, pe + 4) & 0xffff;
    }
    if (b.size() >= 2) return static_cast<std::uint32_t>(static_cast<unsigned char>(b[0])) | static_cast<std::uint32_t>(static_cast<unsigned char>(b[1])) << 8;
    return 0;
}

// Where two files first differ, with the bytes around it, for a failure.
std::string firstDifference(const std::string& x, const std::string& y) {
    std::size_t at = 0;
    while (at < x.size() && at < y.size() && x[at] == y[at]) ++at;
    auto around = [&](const std::string& s) {
        std::string out;
        for (std::size_t i = at > 32 ? at - 32 : 0; i < s.size() && i < at + 64; ++i) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            out += c >= 32 && c < 127 ? std::string(1, static_cast<char>(c)) : std::format("\\x{:02x}", c);
        }
        return out;
    };
    std::string ranges;
    for (std::size_t i = at, n = 0; i < x.size() && i < y.size() && n < 8; ++i) {
        if (x[i] == y[i]) continue;
        std::size_t end = i;
        while (end < x.size() && end < y.size() && x[end] != y[end]) ++end;
        ranges += std::format(" [{}, {})", i, end);
        i = end;
        ++n;
    }
    return std::format("sizes {} and {}, differing at{}:\n  {}\n  {}", x.size(), y.size(), ranges, around(x), around(y));
}

constexpr std::uint32_t amd64 = 0x8664;  // IMAGE_FILE_MACHINE_AMD64

// The configuration windows-amd64-msvc, built on linux/amd64, names the
// toolchain winsdk, which the task msvc_sdk provides (DSL-016, DSL-023).
const char* workspaceText = R"(workspace {
  default_config = windows-amd64-msvc
  rules          = "rules"
}

config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "winsdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

class MsvcTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    int verbosity = 0;  // the client's (ENGINE-006)
    std::string crt, sdk;  // the versions of the msvc CRT and the Windows SDK
    bool rc = false;       // the toolchain has llvm-rc as its rc (CXX-017)

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "msvc-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
    }
    void TearDown() override {
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    // The workspace at dir, with a toolchain task whose tree holds the
    // real programs and CRT and SDK (real) or files that stand for them.
    void workspace(const std::string& dir, bool real) {
        WriteFile(Join(dir, "jolt.workspace"), workspaceText);
        WriteFile(Join(dir, "rules/toolchains.rules"), "toolchain winsdk : msvc { task = msvc_sdk }\n");
        const std::string files = Join(dir, "sdk/files");
        if (real) {
            const std::string xwin(gopp::os::Getenv("JOLT_TEST_XWIN").view());
            copyTree(xwin, files);
            std::vector<std::pair<const char*, const char*>> programs = {{"clang-cl", "clang-cl"}, {"lld-link", "lld-link"}, {"llvm-lib", "llvm-lib"}};
            if (rc) programs.emplace_back("llvm-rc", "llvm-rc");
            for (auto [name, as] : programs) {
                MkdirAll(Join(files, "bin"));
                ASSERT_TRUE(CopyFile(*OnPath(name), Join(files, "bin", as))) << name;
                Chmod(Join(files, "bin", as), 0755);
            }
            auto crts = ReadDirNames(Join(files, "VC/Tools/MSVC"));
            auto sdks = ReadDirNames(Join(files, "Windows Kits/10/Include"));
            ASSERT_EQ(crts.size(), 1u);
            ASSERT_EQ(sdks.size(), 1u);
            crt = crts[0];
            sdk = sdks[0];
        } else {
            crt = "14.44.17.14";
            sdk = "10.0.22621";
            for (const char* p : {"bin/clang-cl", "bin/lld-link", "bin/llvm-lib"}) WriteFile(Join(files, p), "#!/bin/false\n", 0755);
            WriteFile(Join(files, "VC/Tools/MSVC", crt, "include/vcruntime.h"), "\n");
            WriteFile(Join(files, "VC/Tools/MSVC", crt, "lib/x64/msvcrt.lib"), "\n");
            WriteFile(Join(files, "Windows Kits/10/Include", sdk, "ucrt/stdio.h"), "\n");
            WriteFile(Join(files, "Windows Kits/10/Lib", sdk, "ucrt/x64/ucrt.lib"), "\n");
            WriteFile(Join(files, "Windows Kits/10/Lib", sdk, "um/x64/kernel32.lib"), "\n");
        }
        WriteFile(Join(dir, "sdk/jolt.build"), sdkBuild());
    }
    std::string sdkBuild(const std::string& skip = "") const {
        std::string text = "task msvc_sdk {\n  use rule.tree {\n    files = { \".\" = \"files\" }\n  }\n\n  export toolchain {\n    kind     = \"msvc\"\n";
        auto line = [&](const std::string& field, const std::string& value) {
            if (field != skip) text += "    " + field + std::string(9 - field.size(), ' ') + "= " + value + "\n";
        };
        line("cl", "\"tree/bin/clang-cl\"");
        line("link", "\"tree/bin/lld-link\"");
        line("lib", "\"tree/bin/llvm-lib\"");
        if (rc) line("rc", "\"tree/bin/llvm-rc\"");
        line("incpaths", "[\"tree/VC/Tools/MSVC/" + crt + "/include\", \"tree/Windows Kits/10/Include/" + sdk + "/ucrt\"]");
        line("libpaths", "[\"tree/VC/Tools/MSVC/" + crt + "/lib/x64\", \"tree/Windows Kits/10/Lib/" + sdk + "/ucrt/x64\", \"tree/Windows Kits/10/Lib/" + sdk +
                             "/um/x64\"]");
        return text + "  }\n}\n";
    }
    static void copyTree(const std::string& from, const std::string& to) {
        MkdirAll(to);
        for (const auto& rel : WalkTree(from)) {
            const std::string src = Join(from, rel), dst = Join(to, rel);
            if (IsDir(src)) {
                MkdirAll(dst);
                continue;
            }
            ASSERT_TRUE(CopyFile(src, dst)) << src;
            Chmod(dst, 0644);
        }
    }
    // Whether these tests run in a job of another Jolt, as in jolt.verify,
    // whose directories are below /jolt (SANDBOX-009).
    bool nestedInAJob() const { return base == "/jolt" || base.starts_with("/jolt/"); }
    // Whether the real toolchain is there; the reason it isn't otherwise.
    static std::optional<std::string> noToolchain() {
        for (const char* p : {"clang-cl", "lld-link", "llvm-lib"}) {
            if (!OnPath(p)) return std::string(p) + " isn't on PATH: run the tests in nix-shell (shell.nix)";
        }
        if (gopp::os::Getenv("JOLT_TEST_XWIN").view().empty()) return std::string("JOLT_TEST_XWIN isn't set: run the tests in nix-shell (shell.nix)");
        return std::nullopt;
    }
    // A C library, and C and C++ programs, one of which links the library.
    void sources(const std::string& dir) {
        WriteFile(Join(dir, "lib/jolt.build"),
                  "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"src/lib.c\"]\n  cxx.headers  = [\"include/lib.h\"]\n  cxx.incpaths = [\"include\"]\n"
                  "  cxx.flags    = [\"/MD\"]\n  export headers { incpaths = [\"include\"] }\n}\n");
        WriteFile(Join(dir, "lib/include/lib.h"), "int lib_answer(void);\n");
        WriteFile(Join(dir, "lib/src/lib.c"), "#include <stdio.h>\n#include \"lib.h\"\nint lib_answer(void) { return 42; }\n");
        WriteFile(Join(dir, "app/jolt.build"),
                  "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n  cxx.flags   = [\"/MD\", \"/EHsc\"]\n}\n");
        WriteFile(Join(dir, "app/main.cpp"),
                  "#include <iostream>\n#include <string>\n#include <vector>\nextern \"C\" {\n#include \"lib.h\"\n}\n"
                  "int main() {\n  std::vector<std::string> v{\"answer\"};\n  std::cout << v[0] << \" \" << lib_answer() << \"\\n\";\n  return 0;\n}\n");
        WriteFile(Join(dir, "capp/jolt.build"), "task capp {\n  use rule.cxx.executable\n  cxx.sources = [\"main.c\"]\n  cxx.flags   = [\"/MD\"]\n}\n");
        WriteFile(Join(dir, "capp/main.c"), "#include <stdio.h>\nint main(void) {\n  puts(\"hello\");\n  return 0;\n}\n");
    }
    SessionResult run(std::vector<std::string> requests, bool jobs = true, const std::string& at = "", const std::string& in = "") {
        printed.clear();
        SessionOptions o;
        o.cwd = at.empty() ? ws : at;
        o.requests = std::move(requests);
        o.cache_dir = in.empty() ? cache : in;
        o.run_jobs = jobs;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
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
    // The files below dir whose names end with suffix, as paths relative to it.
    static std::vector<std::string> filesEnding(const std::string& dir, const std::string& suffix) {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(dir)) {
            if (rel.ends_with(suffix) && IsRegular(Join(dir, rel))) out.push_back(rel);
        }
        return out;
    }
};

}  // namespace

// ---- evaluation: the commands of the primitives (CXX-004)

TEST_F(MsvcTest, CXX004_S01_TheSameSettingsBecomeMsvcArguments) {
    workspace(ws, false);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"src/a.cpp\"]\n  cxx.optimize = speed\n"
                                          "  cxx.warnings = error\n  cxx.defines  = [\"X=1\"]\n  cxx.incpaths = [\"include\"]\n  cxx.flags    = [\"/GR-\"]\n}\n");
    WriteFile(Join(ws, "lib/src/a.cpp"), "int a() { return 1; }\n");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* c = job(r, "lib", "cxx.compile");
    ASSERT_NE(c, nullptr);
    auto args = shownRun(*c);
    EXPECT_EQ(args[0], "${toolchain.cl}") << joined(args);
    EXPECT_TRUE(inOrder(args, {"/TP", "/std:c++20", "/O2", "/Z7", "/W4", "/WX", "/DX=1", "/Ilib/include", "/GR-"})) << joined(args);
    // /I with the include directory, and the raw flags after the other
    // settings, before the source and the object.
    auto inc = std::find(args.begin(), args.end(), "/Ilib/include");
    auto flag = std::find(args.begin(), args.end(), "/GR-");
    ASSERT_NE(inc, args.end()) << joined(args);
    ASSERT_NE(flag, args.end()) << joined(args);
    EXPECT_LT(inc, flag);
    EXPECT_EQ(args[args.size() - 4], "/c");
    EXPECT_EQ(args.back(), "lib/src/a.cpp");
    EXPECT_EQ(args[args.size() - 3], "/Fo${out}/src/a.cpp.obj");
    // The object is named after the source with .obj (CXX-004 rule 2).
    EXPECT_EQ(c->outputs, std::vector<std::string>{"src/a.cpp.obj"});
}

TEST_F(MsvcTest, CXX004_S01_OptimizeDebugInfoAndStdMapToMsvcOptions) {
    workspace(ws, false);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources    = [\"a.c\", \"b.cpp\"]\n  cxx.optimize   = size\n"
                                          "  cxx.debug_info = false\n  cxx.warnings   = all\n  cxx.c_std      = \"c11\"\n  cxx.std        = \"c++23\"\n}\n");
    WriteFile(Join(ws, "lib/a.c"), "int a(void) { return 1; }\n");
    WriteFile(Join(ws, "lib/b.cpp"), "int b() { return 1; }\n");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& i : r.instances) {
        if (i.task != "lib") continue;
        for (const auto& j : i.jobs) {
            if (j.kind != "cxx.compile") continue;
            auto args = shownRun(j);
            const bool c = j.outputs.front() == "a.c.obj";
            EXPECT_TRUE(inOrder(args, {c ? "/TC" : "/TP", c ? "/std:c11" : "/std:c++latest", "/O1", "/W4"})) << joined(args);
            EXPECT_EQ(std::count(args.begin(), args.end(), "/Z7"), 0) << joined(args);
            EXPECT_EQ(std::count(args.begin(), args.end(), "/WX"), 0) << joined(args);
        }
    }
}

TEST_F(MsvcTest, CXX004_S04_TheSdkDirectoriesAreOnTheCommandLine) {
    workspace(ws, false);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"src/a.cpp\"]\n}\n");
    WriteFile(Join(ws, "lib/src/a.cpp"), "int a() { return 1; }\n");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* c = job(r, "lib", "cxx.compile");
    ASSERT_NE(c, nullptr);
    auto args = shownRun(*c);
    // With /I on cl.exe; clang-cl gets /imsvc in its place, so that the
    // headers of the CRT and the SDK are system headers.
    EXPECT_TRUE(inOrder(args, {"${toolchain.sysinclude}tree/VC/Tools/MSVC/" + crt + "/include",
                               "${toolchain.sysinclude}tree/Windows Kits/10/Include/" + sdk + "/ucrt"}))
        << joined(args);
    // The library directories on the link's.
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    WriteFile(Join(ws, "app/main.cpp"), "int main() { return 0; }\n");
    r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* l = job(r, "app", "cxx.link");
    ASSERT_NE(l, nullptr);
    args = shownRun(*l);
    EXPECT_EQ(args[0], "${toolchain.link}");
    EXPECT_TRUE(inOrder(args, {"/LIBPATH:tree/VC/Tools/MSVC/" + crt + "/lib/x64", "/LIBPATH:tree/Windows Kits/10/Lib/" + sdk + "/ucrt/x64",
                               "/LIBPATH:tree/Windows Kits/10/Lib/" + sdk + "/um/x64", "/OUT:${out}/app.exe", "main.cpp.obj"}))
        << joined(args);
    // An executable is <name>.exe on Windows (CXX-003 rule 2), with its
    // PDB, as debug information is the default (CXX-001 rule 3).
    EXPECT_EQ(l->outputs, (std::vector<std::string>{"app.exe", "app.pdb"}));
}

TEST_F(MsvcTest, CXX004_S07_C23WithMsvcIsAnError) {
    workspace(ws, false);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.c\"]\n  cxx.c_std   = \"c23\"\n}\n");
    WriteFile(Join(ws, "lib/a.c"), "int a(void) { return 1; }\n");
    auto r = run({"lib"}, false);
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("c23"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
}

TEST_F(MsvcTest, CXX002_AssemblyWithMsvcIsAnErrorNamingTheFileAndTheToolchain) {
    workspace(ws, false);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"start.S\"]\n}\n");
    WriteFile(Join(ws, "lib/start.S"), "\n");
    auto r = run({"lib"}, false);
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("start.S"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
}

TEST_F(MsvcTest, CXX004_S08_MsvcLinksArchivesAndLibsWithoutALinkGroup) {
    workspace(ws, false);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"lib.cpp\"]\n}\n");
    WriteFile(Join(ws, "lib/lib.cpp"), "int lib() { return 1; }\n");
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n  cxx.libs    = [\"z\"]\n}\n");
    WriteFile(Join(ws, "app/main.cpp"), "int main() { return 0; }\n");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* l = job(r, "app", "cxx.link");
    ASSERT_NE(l, nullptr);
    auto args = shownRun(*l);
    auto obj = std::find(args.begin(), args.end(), "main.cpp.obj");
    ASSERT_NE(obj, args.end()) << joined(args);
    std::vector<std::string> after(obj + 1, args.end());
    EXPECT_EQ(joined(after), "lib.lib z.lib");
    // The archive is lib.lib (CXX-002 rule 7), built with lib.
    const auto* a = job(r, "lib", "cxx.archive");
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a->outputs, std::vector<std::string>{"lib.lib"});
    auto aargs = shownRun(*a);
    EXPECT_EQ(aargs[0], "${toolchain.lib}");
    EXPECT_TRUE(inOrder(aargs, {"${toolchain.lib_brepro}", "/OUT:${out}/lib.lib", "lib.cpp.obj"})) << joined(aargs);
}

TEST_F(MsvcTest, DSL016_AnMsvcExportWithoutLibpathsIsAnErrorNamingItAndTheTask) {
    workspace(ws, false);
    WriteFile(Join(ws, "sdk/jolt.build"), sdkBuild("libpaths"));
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    WriteFile(Join(ws, "app/main.cpp"), "int main() { return 0; }\n");
    auto r = run({"app"}, false);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("the export toolchain of the task \"msvc_sdk\" has no libpaths"), std::string::npos) << errors(r);
}

TEST_F(MsvcTest, CXX006_ModulesWithAnMsvcToolchainFromATaskAreAnError) {
    workspace(ws, false);
    WriteFile(Join(ws, "net/jolt.build"), "task net {\n  use rule.cxx.library\n  cxx.sources = [\"net.cppm\"]\n  cxx.modules = true\n}\n");
    WriteFile(Join(ws, "net/net.cppm"), "export module net;\n");
    auto r = run({"net"}, false);
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"net\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"windows-amd64-msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
}

// ---- with clang-cl, lld-link and llvm-lib

TEST_F(MsvcTest, DSL016_CxxProgramsAndALibraryBuildForWindowsAmd64) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    sources(ws);
    auto r = run({"app", "capp", "lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string out = Join(ws, ".jolt/out/windows-amd64-msvc");
    for (const char* exe : {"app/bin/app.exe", "capp/bin/capp.exe"}) {
        std::string bytes = ReadFile(Join(out, exe));
        EXPECT_EQ(peMachine(bytes), amd64) << exe;
    }
    auto libs = filesEnding(Join(out, "lib"), "lib.lib");
    ASSERT_EQ(libs.size(), 1u);
    std::string lib = ReadFile(Join(out, "lib", libs[0]));
    EXPECT_TRUE(lib.starts_with("!<arch>\n")) << libs[0];
    // Its objects are COFF objects for amd64.
    auto objs = filesEnding(cache, "lib.c.obj");
    ASSERT_FALSE(objs.empty());
    EXPECT_EQ(peMachine(ReadFile(Join(cache, objs[0]))), amd64);
}

// CXX-019 with an msvc toolchain from a task: clang-cl and lld-link answer
// for x64 Windows, where long has 4 bytes, with the CRT and the SDK of the
// toolchain's artifact. The link checks name /MD: the SDK of the tests has
// the import libraries of the DLL runtime only.
TEST_F(MsvcTest, CXX019_TheChecksAnswerForAnMsvcToolchainFromATask) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "probe/jolt.build"), R"(task probe {
  export probe {
    stdio      = cc.has_header("stdio.h")
    epoll      = cc.has_header("sys/epoll.h")
    checked    = cc.check_header("stdlib.h")
    symbol     = cc.has_header_symbol("limits.h", "INT_MAX")
    long_size  = cc.sizeof("long")
    ptr_size   = cc.sizeof("void*")
    no_type    = cc.sizeof("struct no_such_type")
    align      = cc.alignment("double")
    endian     = cc.endian()
    has_type   = cc.has_type("size_t", includes = ["stddef.h"])
    member     = cc.has_member("struct tm", "tm_year", includes = ["time.h"])
    fopen      = cc.has_function("fopen", flags = ["/MD"])
    no_such    = cc.has_function("no_such_function", flags = ["/MD"])
    compiles   = cxx.compiles("int main() { return 0; }")
    rejects    = cxx.compiles("int main() { return no_such_name; }")
    links      = cc.links("int main(void) { return 0; }", flags = ["/MD"])
    argument   = cc.has_argument("/W4")
    no_arg     = cc.has_argument("/no-such-option-of-cl")
    ucrt       = cc.has_library("ucrt", flags = ["/MD"])
    no_library = cc.has_library("no_such_library", flags = ["/MD"])
  }
}
)");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectTask(o, "probe", InspectLevel::instance);
    std::string errs;
    for (const auto& e : r.errors) errs += e + "\n";
    ASSERT_EQ(r.exit_code, 0) << errs;
    ASSERT_TRUE(r.inspection);
    auto art = r.inspection->artifacts.find("probe");
    ASSERT_NE(art, r.inspection->artifacts.end());
    std::map<std::string, std::string> got;
    for (const auto& [k, v] : art->second) got[k] = v.String();
    const std::map<std::string, std::string> want = {
        {"stdio", "true"},    {"epoll", "false"},  {"checked", "true"},     {"symbol", "true"},  {"long_size", "4"},
        {"ptr_size", "8"},    {"no_type", "-1"},   {"align", "8"},          {"endian", "\"little\""}, {"has_type", "true"},
        {"member", "true"},   {"fopen", "true"},   {"no_such", "false"},    {"compiles", "true"}, {"rejects", "false"},
        {"links", "true"},    {"argument", "true"}, {"no_arg", "false"},    {"ucrt", "true"},    {"no_library", "false"},
    };
    EXPECT_EQ(got, want);
}

TEST_F(MsvcTest, CXX001_S05_ClangClAndLldLinkBuildByteIdenticalArtifactsInTwoWorkspaces) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    const std::string other = Join(base, "a-workspace-at-a-longer-path"), otherCache = Join(base, "cache2");
    for (const auto& dir : {ws, other}) {
        workspace(dir, true);
        sources(dir);
    }
    // With debug information, the default (CXX-004 rule 6).
    auto r = run({"app", "capp", "lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"app", "capp", "lib"}, true, other, otherCache);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Each object, the archive, the executables and their PDBs, byte for
    // byte, and none names its workspace (CXX-001 rules 3 and 5, CXX-004
    // rule 15).
    std::vector<std::pair<std::string, std::string>> pairs;
    for (const char* name : {"main.cpp.obj", "main.c.obj", "lib.c.obj"}) {
        auto a = filesEnding(cache, std::string("/") + name), b = filesEnding(otherCache, std::string("/") + name);
        ASSERT_EQ(a.size(), 1u) << name;
        ASSERT_EQ(b.size(), 1u) << name;
        pairs.emplace_back(Join(cache, a[0]), Join(otherCache, b[0]));
    }
    const std::string out = ".jolt/out/windows-amd64-msvc";
    auto lib = filesEnding(Join(ws, out, "lib"), "lib.lib");
    ASSERT_EQ(lib.size(), 1u);
    // lib, like llvm-lib, names an archive's members by the paths of its
    // objects, which are fixed, /jolt/deps/..., except where these tests
    // run in another Jolt's job (jolt.verify), whose own directories are
    // below /jolt: the jobs see theirs at their real paths (SANDBOX-009).
    // So does lld-link's PDB there, by the real paths of lld-link and of the
    // objects on its command line, and the executable through the PDB's
    // signature (/Brepro): there, these are only checked for the
    // workspaces' paths.
    std::vector<std::pair<std::string, std::string>> nested;
    auto& linked = nestedInAJob() ? nested : pairs;
    linked.emplace_back(Join(ws, out, "lib", lib[0]), Join(other, out, "lib", lib[0]));
    for (const char* f : {"app/bin/app.exe", "capp/bin/capp.exe"}) linked.emplace_back(Join(ws, out, f), Join(other, out, f));
    for (const char* task : {"app", "capp"}) {
        auto pdbs = filesEnding(Join(ws, out, task), ".pdb");
        ASSERT_EQ(pdbs.size(), 1u) << task << " has no PDB";
        linked.emplace_back(Join(ws, out, task, pdbs[0]), Join(other, out, task, pdbs[0]));
        // lld-link records the link's directory by its fixed path
        // (/pdbsourcepath).
        EXPECT_NE(ReadFile(Join(ws, out, task, pdbs[0])).find(std::string("/jolt/ws/") + task), std::string::npos) << pdbs[0];
    }
    auto same = [&] {
        for (const auto& [a, b] : pairs) {
            std::string x = ReadFile(a), y = ReadFile(b);
            EXPECT_FALSE(x.empty()) << a;
            EXPECT_TRUE(x == y) << a << " and " << b << " differ: " << firstDifference(x, y);
            for (const auto& dir : {ws, other}) {
                EXPECT_EQ(x.find(dir), std::string::npos) << a << " names " << dir;
                EXPECT_EQ(y.find(dir), std::string::npos) << b << " names " << dir;
            }
        }
        for (const auto& [a, b] : nested) {
            const std::string x = ReadFile(a), y = ReadFile(b);
            for (const auto& dir : {ws, other}) {
                EXPECT_EQ(x.find(dir), std::string::npos) << a << " names " << dir;
                EXPECT_EQ(y.find(dir), std::string::npos) << b << " names " << dir;
            }
        }
    };
    same();
    nested.clear();
    // The executables without debug information too.
    for (const auto& dir : {ws, other}) {
        WriteFile(Join(dir, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  requires       = [lib]\n  cxx.sources    = [\"main.cpp\"]\n"
                                               "  cxx.flags      = [\"/MD\", \"/EHsc\"]\n  cxx.debug_info = false\n}\n");
        WriteFile(Join(dir, "capp/jolt.build"),
                  "task capp {\n  use rule.cxx.executable\n  cxx.sources    = [\"main.c\"]\n  cxx.flags      = [\"/MD\"]\n  cxx.debug_info = false\n}\n");
    }
    r = run({"app", "capp"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"app", "capp"}, true, other, otherCache);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    pairs.clear();
    for (const char* f : {"app/bin/app.exe", "capp/bin/capp.exe"}) pairs.emplace_back(Join(ws, out, f), Join(other, out, f));
    same();
}

TEST_F(MsvcTest, CXX004_S11_ClangClGetsTheSdkDirectoriesAsSystemHeaders) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"src/a.cpp\"]\n  cxx.headers  = [\"include/a.h\"]\n"
                                          "  cxx.incpaths = [\"include\"]\n  cxx.warnings = error\n  cxx.flags    = [\"/MD\"]\n}\n");
    WriteFile(Join(ws, "lib/include/a.h"), "#define A 1\n");
    WriteFile(Join(ws, "lib/src/a.cpp"), "#include <stdio.h>\n#include \"a.h\"\nint a() { return A; }\n");
    verbosity = 2;
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The command as the debug level shows it (ENGINE-006).
    const std::size_t at = printed.find("cxx.compile src/a.cpp.obj\ncommand: ");
    ASSERT_NE(at, std::string::npos) << printed;
    const std::size_t from = printed.find("command: ", at);
    const std::string command = printed.substr(from, printed.find('\n', from) - from);
    // The msvc CRT's and the Windows SDK's include directories, from the
    // staged artifact of msvc_sdk, with /imsvc (CXX-004 rule 10)...
    for (const std::string& dir : {"/tree/VC/Tools/MSVC/" + crt + "/include", "/tree/Windows Kits/10/Include/" + sdk + "/ucrt"}) {
        const std::size_t d = command.find(dir + " ");
        ASSERT_NE(d, std::string::npos) << dir << " isn't on " << command;
        // Its argument starts after the last " /" before it: the staged
        // artifact's path has no space before a slash.
        const std::size_t arg = command.rfind(" /", d) + 1;
        EXPECT_EQ(command.substr(arg, 6), "/imsvc") << command;
    }
    // ...and the compile's own incpath with /I.
    EXPECT_NE(command.find(" /I" + Join(ws, "lib/include") + " "), std::string::npos) << command;
}

TEST_F(MsvcTest, CXX004_S06_ArchivesAreDeterministicWithLlvmLibWithoutBrepro) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    sources(ws);
    auto r = run({"lib"});
    // llvm-lib rejects /Brepro: the archive job succeeds only without it
    // (CXX-004 rule 13).
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto libs = filesEnding(Join(ws, ".jolt/out/windows-amd64-msvc/lib"), "lib.lib");
    ASSERT_EQ(libs.size(), 1u);
    const std::string first = ReadFile(Join(ws, ".jolt/out/windows-amd64-msvc/lib", libs[0]));
    RemoveAll(cache);
    RemoveAll(Join(ws, ".jolt"));
    r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded lib@windows-amd64-msvc cxx.archive"), std::string::npos) << printed;
    // The members' names are the objects' real paths in another Jolt's
    // job (see CXX001_S05_ClangClAndLldLinkBuildByteIdenticalArtifactsInTwoWorkspaces).
    if (nestedInAJob()) GTEST_SKIP() << "the jobs of a Jolt in a job see their directories at their real paths (SANDBOX-009)";
    EXPECT_TRUE(first == ReadFile(Join(ws, ".jolt/out/windows-amd64-msvc/lib", libs[0])));
}

TEST_F(MsvcTest, CXX004_S05_ShowIncludesLinesArentShownOrLogged) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"a.cpp\"]\n  cxx.warnings = all\n  cxx.flags    = [\"/MD\"]\n}\n");
    WriteFile(Join(ws, "lib/a.cpp"), "#include <stdio.h>\nint a(int unused) { return 1; }\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("unused"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("Note: including file:"), std::string::npos) << printed;
    std::size_t logs = 0;
    for (const auto& f : filesEnding(Join(ws, ".jolt"), ".log")) {
        std::string text = ReadFile(Join(ws, ".jolt", f));
        EXPECT_EQ(text.find("Note: including file:"), std::string::npos) << f;
        if (text.find("unused") != std::string::npos) ++logs;
    }
    EXPECT_GE(logs, 1u) << "no log has the warning";
}

TEST_F(MsvcTest, CXX004_S04_TheClientsIncludeVariableDoesntReachTheCompile) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    const std::string extra = Join(base, "include");
    WriteFile(Join(extra, "only_in_include.h"), "#define ONLY 1\n");
    WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.c\"]\n  cxx.flags   = [\"/MD\"]\n}\n");
    WriteFile(Join(ws, "lib/a.c"), "#include <only_in_include.h>\nint a(void) { return ONLY; }\n");
    const auto [savedInclude, hadInclude] = gopp::os::LookupEnv("INCLUDE");
    const std::string saved(savedInclude.view());
    gopp::os::Setenv("INCLUDE", extra);
    auto r = run({"lib"});
    if (hadInclude) gopp::os::Setenv("INCLUDE", saved);
    else gopp::os::Unsetenv("INCLUDE");
    // clang-cl reads INCLUDE, like cl.exe: the compile finds the header only
    // if the variable reaches it (CXX-004 rule 10, SANDBOX-001 rule 9).
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE((printed + errors(r)).find("only_in_include.h"), std::string::npos) << printed << errors(r);
}

TEST_F(MsvcTest, IDENT002_S18_WithMsvcEveryCandidateCountsByContent) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "lib/jolt.build"),
              "task lib {\n  use rule.cxx.library\n  cxx.sources    = [\"a.cpp\", \"b.cpp\"]\n  cxx.candidates = [\"data/unused.bin\"]\n  cxx.flags      = [\"/MD\"]\n}\n");
    WriteFile(Join(ws, "lib/a.cpp"), "int a() { return 1; }\n");
    WriteFile(Join(ws, "lib/b.cpp"), "int b() { return 2; }\n");
    WriteFile(Join(ws, "lib/data/unused.bin"), "1\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find("succeeded lib@windows-amd64-msvc cxx.compile"), std::string::npos) << printed;
    WriteFile(Join(ws, "lib/data/unused.bin"), "2\n");
    r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded lib@windows-amd64-msvc cxx.compile a.cpp.obj"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded lib@windows-amd64-msvc cxx.compile b.cpp.obj"), std::string::npos) << printed;
}

TEST_F(MsvcTest, IDENT002_AHeaderTheCompileReadIsInItsIncludeRecord) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "lib/jolt.build"),
              "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"a.cpp\", \"b.cpp\"]\n  cxx.headers  = [\"include/a.h\", \"include/b.h\"]\n"
              "  cxx.incpaths = [\"include\"]\n  cxx.flags    = [\"/MD\"]\n}\n");
    WriteFile(Join(ws, "lib/include/a.h"), "#define A 1\n");
    WriteFile(Join(ws, "lib/include/b.h"), "#define B 2\n");
    WriteFile(Join(ws, "lib/a.cpp"), "#include \"a.h\"\nint a() { return A; }\n");
    WriteFile(Join(ws, "lib/b.cpp"), "#include \"b.h\"\nint b() { return B; }\n");
    auto first = run({"lib"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // /showIncludes names a.h for a.cpp only: changing it compiles a.cpp
    // again, and b.cpp hits (IDENT-002 rule 5).
    WriteFile(Join(ws, "lib/include/a.h"), "#define A 3\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded lib@windows-amd64-msvc cxx.compile a.cpp.obj"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("succeeded lib@windows-amd64-msvc cxx.compile b.cpp.obj"), std::string::npos) << printed;
}

// CXX-015 S07, rule 7: with cxx.split_debug the PDBs of an executable and
// of a DLL are in the debug artifact, and none is in bin.
TEST_F(MsvcTest, CXX015_S07_WithMsvcThePdbMovesIntoTheDebugArtifact) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "core/jolt.build"),
              "task core {\n  use rule.cxx.library\n  cxx.sources     = [\"core.c\"]\n  cxx.headers     = [\"core.h\"]\n  cxx.shared      = true\n"
              "  cxx.split_debug = true\n  cxx.flags       = [\"/MD\"]\n  export headers { incpaths = [\".\"] }\n}\n");
    WriteFile(Join(ws, "core/core.h"), "int core(void);\n");
    WriteFile(Join(ws, "core/core.c"), "#include \"core.h\"\n__declspec(dllexport) int core(void) { return 42; }\n");
    WriteFile(Join(ws, "app/jolt.build"),
              "task app {\n  use rule.cxx.executable\n  requires        = [core]\n  cxx.sources     = [\"main.c\"]\n  cxx.split_debug = true\n"
              "  cxx.flags       = [\"/MD\"]\n}\n");
    WriteFile(Join(ws, "app/main.c"), "#include \"core.h\"\nint main(void) { return core() == 42 ? 0 : 1; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string out = Join(ws, ".jolt/out/windows-amd64-msvc/app");
    EXPECT_TRUE(IsRegular(Join(out, "bin/app.exe")));
    EXPECT_TRUE(IsRegular(Join(out, "bin/core.dll")));
    EXPECT_TRUE(filesEnding(Join(out, "bin"), ".pdb").empty());
    auto pdbs = filesEnding(Join(out, "debug"), ".pdb");
    std::sort(pdbs.begin(), pdbs.end());
    EXPECT_EQ(pdbs, (std::vector<std::string>{"app.pdb", "core.pdb"}));
    // The program names its PDB by its file name only (/PDBALTPATH:%_PDB%).
    const std::string exe = ReadFile(Join(out, "bin/app.exe"));
    EXPECT_NE(exe.find("app.pdb"), std::string::npos);
    EXPECT_EQ(exe.find("/app.pdb"), std::string::npos);
}

// ---- Windows resources with llvm-rc (CXX-017)

TEST_F(MsvcTest, CXX017_S08_ResourcesWithMsvcAndLlvmRc) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    if (!OnPath("llvm-rc")) GTEST_SKIP() << "llvm-rc isn't on PATH: run the tests in nix-shell (shell.nix)";
    rc = true;
    workspace(ws, true);
    std::string ico;
    {
        // One 1x1 32-bit image.
        auto le = [](std::string& s, std::uint64_t v, int n) {
            for (int k = 0; k < n; ++k) s += static_cast<char>(v >> (8 * k) & 0xff);
        };
        std::string dib;
        for (auto [v, n] : std::vector<std::pair<std::uint64_t, int>>{{40, 4}, {1, 4}, {2, 4}, {1, 2}, {32, 2}, {0, 4}, {0, 4}, {0, 4}, {0, 4}, {0, 4}, {0, 4},
                                                                      {0xff336699, 4}, {0, 4}}) {
            le(dib, v, n);
        }
        for (auto [v, n] : std::vector<std::pair<std::uint64_t, int>>{{0, 2}, {1, 2}, {1, 2}, {0x0101, 2}, {0, 2}, {1, 2}, {32, 2}, {dib.size(), 4}, {22, 4}}) {
            le(ico, v, n);
        }
        ico += dib;
    }
    const std::string manifest = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\"/>\n";
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources      = [\"main.c\"]\n  cxx.headers      = [\"resource.h\"]\n"
                                          "  cxx.resources    = [\"app.rc\"]\n  cxx.candidates   = [\"app.ico\"]\n  cxx.flags        = [\"/MD\"]\n"
                                          "  cxx.version      = \"2.5.1\"\n  cxx.version_info = { \"CompanyName\" = \"Acme \u00c5B\" }\n"
                                          "  cxx.manifest     = \"app.manifest\"\n}\n");
    WriteFile(Join(ws, "app/main.c"), "int main(void) { return 0; }\n");
    WriteFile(Join(ws, "app/resource.h"), "#define IDI_APP 101\n");
    WriteFile(Join(ws, "app/app.rc"), "#include \"resource.h\"\nIDI_APP ICON \"app.ico\"\n");
    WriteFile(Join(ws, "app/app.ico"), ico);
    WriteFile(Join(ws, "app/app.manifest"), manifest);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // llvm-rc on app.rc writes app.rc.res, and the link gets /MANIFEST:NO.
    const auto* res = job(r, "app", "cxx.resource");
    ASSERT_NE(res, nullptr);
    EXPECT_EQ(res->outputs, std::vector<std::string>{"app.rc.res"});
    const auto* link = job(r, "app", "cxx.link");
    ASSERT_NE(link, nullptr);
    auto args = shownRun(*link);
    EXPECT_NE(std::find(args.begin(), args.end(), "/MANIFEST:NO"), args.end()) << joined(args);
    const auto all = PeResources(ReadFile(Join(ws, ".jolt/out/windows-amd64-msvc/app/bin/app.exe")));
    std::size_t groups = 0, icons = 0, manifests = 0;
    for (const auto& x : all) {
        if (x.type == 14) {
            ++groups;
            EXPECT_EQ(x.id, 101u);
        }
        if (x.type == 3) {
            ++icons;
            EXPECT_EQ(x.data, IconImages(ico).at(0));
        }
        if (x.type == 24) {
            ++manifests;
            EXPECT_EQ(x.id, 1u);
            EXPECT_EQ(x.data, manifest);
        }
        if (x.type == 16) {
            auto v = ParseVersionInfo(x.data);
            ASSERT_TRUE(v);
            EXPECT_EQ(v->file_ms, 0x00020005u);
            EXPECT_EQ(v->file_ls, 0x00010000u);
            EXPECT_EQ(v->strings["040904B0"]["CompanyName"], "Acme \u00c5B");
            EXPECT_EQ(v->strings["040904B0"]["FileVersion"], "2.5.1");
        }
    }
    EXPECT_EQ(groups, 1u);
    EXPECT_EQ(icons, 1u);
    EXPECT_EQ(manifests, 1u);
}

// Rule 10: an msvc toolchain from a task whose export names no rc can't
// compile resources: the build fails before any job runs.
TEST_F(MsvcTest, CXX017_AnMsvcToolchainWithoutRcFails) {
    workspace(ws, false);
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources   = [\"main.c\"]\n  cxx.resources = [\"app.rc\"]\n}\n");
    WriteFile(Join(ws, "app/main.c"), "int main(void) { return 0; }\n");
    WriteFile(Join(ws, "app/app.rc"), "\n");
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* name : {"\"winsdk\"", "\"app\"", "rc"}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
}

// CXX-016 S03, rule 8: clang-cl creates the precompiled header from a stub
// with /Yc and /FI, the compiles use it with /Yu, /FI and /Fp, and the
// archive holds the cxx.pch job's object after those of the sources.
TEST_F(MsvcTest, CXX016_S03_MsvcCreatesThePrecompiledHeaderFromAStubAndArchivesItsObject) {
    if (auto why = noToolchain()) GTEST_SKIP() << *why;
    workspace(ws, true);
    WriteFile(Join(ws, "core/jolt.build"),
              "task core {\n  use rule.cxx.library\n  cxx.sources = [\"src/a.cpp\", \"src/b.cpp\"]\n  cxx.headers = [\"src/config.hpp\"]\n"
              "  cxx.pch     = \"src/pch.hpp\"\n  cxx.flags   = [\"/MD\", \"/EHsc\"]\n}\n");
    WriteFile(Join(ws, "core/src/pch.hpp"), "#pragma once\n#include <vector>\n#include \"config.hpp\"\n");
    WriteFile(Join(ws, "core/src/config.hpp"), "#pragma once\nconstexpr int base = 40;\n");
    WriteFile(Join(ws, "core/src/a.cpp"), "int a() { std::vector<int> v{base, 1}; return v[0] + v[1]; }\n");
    WriteFile(Join(ws, "core/src/b.cpp"), "int b() { std::vector<int> v{base}; return v[0]; }\n");
    auto r = run({"core"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto args = [](const jolt::dsl::DeclaredJob& j) {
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
    };
    const auto* pch = job(r, "core", "cxx.pch");
    ASSERT_NE(pch, nullptr);
    EXPECT_NE(args(*pch).find(" /Yc<core/src/pch.hpp> /FI<core/src/pch.hpp> /Fp${out}/pch.hpp.cxx.pch ${toolchain.pch_no_timestamp} "), std::string::npos) << args(*pch);
    EXPECT_NE(args(*pch).find(" ${tmp}/pch.cpp "), std::string::npos) << args(*pch);
    std::size_t compiles = 0;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (i.task != "core" || j.kind != "cxx.compile") continue;
            ++compiles;
            EXPECT_NE(args(j).find(" /Yu<core/src/pch.hpp> /FI<core/src/pch.hpp> /Fp<" + pch->id + ":pch.hpp.cxx.pch> "), std::string::npos) << args(j);
        }
    }
    EXPECT_EQ(compiles, 2u);
    auto libs = filesEnding(Join(ws, ".jolt/out/windows-amd64-msvc/core"), "core.lib");
    ASSERT_EQ(libs.size(), 1u);
    const std::string lib = ReadFile(Join(ws, ".jolt/out/windows-amd64-msvc/core", libs[0]));
    EXPECT_NE(lib.find("pch.hpp.cxx.pch.obj"), std::string::npos);
    // The archive's members in the order of its command: the precompiled
    // header's object after the sources' (an archive keeps long member
    // names in a table ahead of the members, so the file's bytes don't
    // show the order).
    const auto* archive = job(r, "core", "cxx.archive");
    ASSERT_NE(archive, nullptr);
    const std::string members = args(*archive);
    const auto a = members.find("a.cpp.obj"), b = members.find("b.cpp.obj"), p = members.find("pch.hpp.cxx.pch.obj");
    ASSERT_NE(a, std::string::npos);
    ASSERT_NE(b, std::string::npos);
    ASSERT_NE(p, std::string::npos);
    EXPECT_LT(a, p);
    EXPECT_LT(b, p);
    // The precompiled header is in no artifact (rule 13).
    EXPECT_TRUE(filesEnding(Join(ws, ".jolt/out/windows-amd64-msvc/core"), ".pch").empty());
}
