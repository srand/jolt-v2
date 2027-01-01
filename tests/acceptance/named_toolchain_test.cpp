// End-to-end tests of toolchains defined in the rules directory and named
// by configurations (DSL-023), built with the machine's gcc.
#include "engine/session.hpp"
#include "ident/fingerprint.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <set>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class NamedToolchainTest : public WorkspaceTest {
protected:
    std::string version;  // the machine's gcc's, as it reports it
    std::string major;    // and up to its first dot

    void SetUp() override {
        auto v = jolt::ident::Output({"g++", "-dumpfullversion"});
        if (!v) GTEST_SKIP() << "no g++ on PATH";
        version = *v;
        while (!version.empty() && (version.back() == '\n' || version.back() == '\r')) version.pop_back();
        major = version.substr(0, version.find('.'));
        makeWorkspace("named-toolchain-");
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <cstdio>\nint main() { std::printf(\"hello\\n\"); }\n");
    }

    // A workspace whose configuration linux-amd64 names toolchain, as
    // written, and whose rules define the given toolchains.
    void workspace(const std::string& toolchain, const std::string& definitions) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n}\n");
        write("rules/toolchains.rules", definitions);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.probe_toolchains = probeToolchains;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    bool probeToolchains = false;  // jolt build --probe-toolchains (IDENT-003)
    std::string program() { return jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/app/bin/app")}).value_or(""); }

    // SANDBOX-001 rule 3, S18: a job of the machine's toolchain, cxx and cc
    // in /usr/bin, reads of a system library directory only its
    // toolchain's runtime files: an <iostream> program builds and runs, a
    // link with -lz of /usr/lib/x86_64-linux-gnu fails, and one that
    // requires zlib as a system library (DSL-018 rule 7) succeeds.
    void machineToolchainLinksNoUndeclaredSystemLibrary(const std::string& kind, const std::string& cxx, const std::string& cc) {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!IsRegular(cxx) || !IsRegular(cc)) GTEST_SKIP() << "there is no " << cxx;
        const std::string multiarch = "/usr/lib/x86_64-linux-gnu";
        if (!IsRegular(multiarch + "/libz.so") && !IsRegular(multiarch + "/libz.a")) GTEST_SKIP() << "there is no libz in " << multiarch;
        workspace("\"machine\"", "toolchain machine : " + kind + " {\n  cxx = \"" + cxx + "\"\n  cc  = \"" + cc + "\"\n}\n");
        write("rules/system.rules", "syslib zlib { libs = [\"z\"] }\n");
        write("app/main.cpp", "#include <iostream>\nint main() { std::cout << \"hello\\n\"; }\n");
        auto r = run({"app@linux-amd64"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(program(), "hello\n");
        // -lz, which the link would find in /usr/lib/x86_64-linux-gnu
        // outside the sandbox.
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.libs    = [\"z\"]\n}\n");
        r = run({"app@linux-amd64"});
        EXPECT_NE(r.exit_code, 0) << printed;
        // GNU ld's "cannot find -lz", lld's "unable to find library -lz".
        const std::string said = errors(r) + printed;
        EXPECT_TRUE(said.find("cannot find -lz") != std::string::npos || said.find("unable to find library -lz") != std::string::npos) << said;
        // The same library as a system library it links.
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.zlib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        r = run({"app@linux-amd64"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(program(), "hello\n");
    }

    // The machine's toolchain of kind, cxx and cc in /usr/bin, as the
    // configuration's, and app's main.cpp an <iostream> program; the
    // reason to skip if the machine can't run it.
    std::optional<std::string> machineToolchain(const std::string& kind, const std::string& cxx, const std::string& cc) {
        if (auto why = jolt::sandbox::Unavailable()) return *why;
        if (!IsRegular(cxx) || !IsRegular(cc)) return "there is no " + cxx;
        if (OnMacOS && kind == "gcc" && cxx == "/usr/bin/g++") return cxx + " is Apple's clang";
        workspace("\"machine\"", "toolchain machine : " + kind + " {\n  cxx = \"" + cxx + "\"\n  cc  = \"" + cc + "\"\n}\n");
        write("app/main.cpp", "#include <iostream>\nint main() { std::cout << \"hello\\n\"; }\n");
        return std::nullopt;
    }

    // SANDBOX-001 rule 3, S19: the machine's toolchain links app with
    // -static, reading libc.a and the files libm.a names; skipped where
    // its library directories hold no libc.a.
    void machineToolchainLinksStatically(const std::string& kind, const std::string& cxx, const std::string& cc) {
        if (auto why = machineToolchain(kind, cxx, cc)) GTEST_SKIP() << *why;
        auto libca = jolt::ident::Output({cxx, "-print-file-name=libc.a"});
        if (!libca || !libca->starts_with("/")) GTEST_SKIP() << cxx << " finds no libc.a";
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
        auto r = run({"app@linux-amd64"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(program(), "hello\n");
        // A static executable: it names no shared library.
        EXPECT_TRUE(jolt::ident::NeededLibraries(Join(ws, ".jolt/out/linux-amd64/app/bin/app")).empty());
    }

    // SANDBOX-001 rule 9, S23: in a Nix shell, whose PATH has first a
    // directory with an ld and as that a machine toolchain's job can't run
    // (here programs that fail), the machine's toolchain links with its
    // own ld, of its driver's directory /usr/bin; and, its ar first on that
    // PATH too, archives a library with its own ar (IDENT-001 rule 9, S15).
    void machineToolchainLinksWithItsOwnLd(const std::string& kind, const std::string& cxx, const std::string& cc) {
        if (auto why = machineToolchain(kind, cxx, cc)) GTEST_SKIP() << *why;
        if (!IsRegular("/usr/bin/ld")) GTEST_SKIP() << "there is no /usr/bin/ld";
        write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"a.h\"]\n"
                                "  export headers { incpaths = [\".\"] }\n}\n");
        write("lib/a.h", "#pragma once\nconst char* greeting();\n");
        write("lib/a.cpp", "#include \"a.h\"\nconst char* greeting() { return \"hello\"; }\n");
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <iostream>\n#include \"a.h\"\nint main() { std::cout << greeting() << \"\\n\"; }\n");
        const std::string fake = FakeBinutils(Join(Dir(ws), "nixshell"));
        const std::string path(gopp::os::Getenv("PATH").view());
        gopp::os::Setenv("PATH", fake + jolt::testing::PathSep + path);
        auto r = run({"app@linux-amd64"});
        gopp::os::Setenv("PATH", path);
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(program(), "hello\n");
        EXPECT_EQ(printed.find("not the toolchain's"), std::string::npos) << printed;
        EXPECT_NE(printed.find("cxx.archive liblib.a"), std::string::npos) << printed;
    }

    // SANDBOX-001 rule 9: the PATH of a job of the machine's toolchain
    // lists the directories of its programs and no library directory, as
    // those of the runtime files its linker's --trace names
    // (/usr/lib/x86_64-linux-gnu, /lib64, gcc's /usr/lib/gcc/<triple>/<n>).
    void machineToolchainsJobPathHoldsNoLibraryDirectory(const std::string& kind, const std::string& cxx, const std::string& cc) {
        if (auto why = machineToolchain(kind, cxx, cc)) GTEST_SKIP() << *why;
        HelperOnPath();  // host jolttest
        write("rules/hosts.rules", "host jolttest\n");
        write("rules/path.rules", "rule path {\n  use host.jolttest\n  job {\n    outputs = [\"path.txt\"]\n"
                                  "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"getenv\", \"PATH\", \"${out}/path.txt\"]\n  }\n"
                                  "  export out { files = outputs(\"\") }\n}\n");
        write("app/jolt.build", "task app {\n  use rule.path\n}\n");
        auto r = run({"app@linux-amd64"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        const std::string jobPath = ReadFile(Join(ws, ".jolt/out/linux-amd64/app/out/path.txt"));
        // The library directories the driver reports that aren't also
        // program directories, and the system library directories.
        std::set<std::string> programDirs, libraryDirs;
        auto dirsOf = [](const std::string& list, std::set<std::string>& to, const std::set<std::string>* except) {
            std::string rest = list;
            if (rest.starts_with("=")) rest.erase(0, 1);
            for (std::size_t a = 0; a <= rest.size();) {
                std::size_t c = rest.find(':', a);
                if (c == std::string::npos) c = rest.size();
                if (auto d = Canonical(rest.substr(a, c - a)); c > a && !d.empty() && !(except && except->contains(d))) to.insert(d);
                a = c + 1;
            }
        };
        auto dirs = jolt::ident::Output({cxx, "-print-search-dirs"}).value_or("");
        for (int pass = 0; pass < 2; ++pass) {
            for (std::size_t k = 0; k < dirs.size();) {
                std::size_t nl = dirs.find('\n', k);
                if (nl == std::string::npos) nl = dirs.size();
                const std::string line = dirs.substr(k, nl - k);
                k = nl + 1;
                if (pass == 0 && line.starts_with("programs: ")) dirsOf(line.substr(10), programDirs, nullptr);
                if (pass == 1 && line.starts_with("libraries: ")) dirsOf(line.substr(11), libraryDirs, &programDirs);
            }
        }
        ASSERT_FALSE(libraryDirs.empty()) << dirs;
        for (const char* d : {"/lib", "/lib64", "/usr/lib", "/usr/lib64", "/usr/lib/x86_64-linux-gnu"}) {
            if (auto c = Canonical(d); !c.empty()) libraryDirs.insert(c);
        }
        ASSERT_FALSE(jobPath.empty());
        for (std::size_t a = 0; a <= jobPath.size();) {
            std::size_t c = jobPath.find(':', a);
            if (c == std::string::npos) c = jobPath.size();
            const std::string entry = jobPath.substr(a, c - a);
            a = c + 1;
            EXPECT_FALSE(libraryDirs.contains(Canonical(entry))) << entry << " on the job's PATH " << jobPath;
        }
        // The driver's directory is on it.
        EXPECT_NE((":" + jobPath + ":").find(":" + Dir(cxx) + ":"), std::string::npos) << jobPath;
    }

    // SANDBOX-001 rule 19, S30: the toolchain cxx and cc, a gcc for glibc,
    // links app's <iostream> program dynamically against libstdc++.so.6,
    // which its loader finds in a directory below libs (the system library
    // directories, or the Nix store through the program's RUNPATH), and a
    // workspace rule job of the task unittests runs the program, which
    // writes whether it can read
    // /usr/lib/x86_64-linux-gnu/libbz2.so.1.0, which neither the program
    // nor the toolchain's programs load. Skipped where the toolchain
    // doesn't link it that way, or the machine has no libbz2.so.1.0 there.
    void jobRunsADynamicallyLinkedProgram(const std::string& cxx, const std::string& cc, const std::string& libs) {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::ident::Output({cxx, "-dumpversion"})) GTEST_SKIP() << "there is no " << cxx;
        const std::string libbz2 = "/usr/lib/x86_64-linux-gnu/libbz2.so.1.0";
        if (!IsRegular(libbz2)) GTEST_SKIP() << "there is no " << libbz2 << " on this machine";
        workspace("\"dyn\"", "toolchain dyn : gcc {\n  cxx = \"" + cxx + "\"\n  cc  = \"" + cc + "\"\n}\n");
        write("rules/run.rules", "rule run.program {\n  param program: list<path> = deps.bin.program\n  for each p in program {\n    job {\n"
                                 "      inputs  = [p]\n      outputs = [\"ran.txt\"]\n      run     = [p, \"${out}/ran.txt\", \"" +
                                     libbz2 + "\"]\n    }\n  }\n"
                                     "  export out { files = outputs(\"\") }\n}\n");
        write("app/main.cpp", "#include <fstream>\n#include <iostream>\nint main(int argc, char** argv) {\n"
                              "    std::ofstream out(argv[1]);\n    out << \"hello\\n\";\n"
                              "    for (int k = 2; k < argc; ++k) {\n        std::ifstream f(argv[k]);\n"
                              "        if (*argv[k]) out << argv[k] << (f ? \" readable\" : \" unreadable\") << \"\\n\";\n    }\n}\n");
        write("tests/jolt.build", "task unittests {\n  requires = [app]\n  use rule.run.program\n}\n");
        auto r = run({"app@linux-amd64"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        const std::string exe = Join(ws, ".jolt/out/linux-amd64/app/bin/app");
        const auto needed = jolt::ident::NeededLibraries(exe);
        if (std::find(needed.begin(), needed.end(), "libstdc++.so.6") == needed.end()) GTEST_SKIP() << cxx << " doesn't link libstdc++.so.6 dynamically";
        std::string libstdcxx;
        for (const auto& l : jolt::ident::SharedLibraries(exe)) {
            if (Base(l) == "libstdc++.so.6") libstdcxx = Canonical(l);
        }
        if (!libstdcxx.starts_with(libs)) GTEST_SKIP() << "the loader finds libstdc++.so.6 of " << cxx << " at \"" << libstdcxx << "\", not below " << libs;
        r = run({"unittests@linux-amd64"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        const std::string ran = ReadFile(Join(ws, ".jolt/out/linux-amd64/unittests/out/ran.txt"));
        EXPECT_TRUE(ran.starts_with("hello\n")) << ran;
        EXPECT_NE(ran.find(libbz2 + " unreadable\n"), std::string::npos) << ran;
    }
};

}  // namespace

TEST_F(NamedToolchainTest, DSL023_S01_AConfigurationNamesADefinedToolchain) {
    // The machine's gcc, by the major version it is a prefix of, and its
    // go, by major.minor, which the configuration names beside it
    // (DSL-005); the build has no Go jobs (GO-001).
    auto goVersion = jolt::ident::Output({"go", "env", "GOVERSION"});  // go1.26.8
    if (!goVersion || !goVersion->starts_with("go")) GTEST_SKIP() << "no go on PATH";
    std::string go = goVersion->substr(2);
    go = go.substr(0, go.find('.', go.find('.') + 1));  // 1.26
    while (!go.empty() && (go.back() == '\n' || go.back() == '\r')) go.pop_back();
    workspace("[\"gcc" + major + "\", \"golang\"]",
              "toolchain gcc" + major + " : gcc { version = \"" + major + "\" }\ntoolchain golang : go { version = \"" + go + "\" }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_TheWholeVersionMatchesToo) {
    workspace("\"exact\"", "toolchain exact : gcc { version = \"" + version + "\" }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_S02_AToolchainWhoseVersionIsntFoundIsAnError) {
    // 99 is no prefix of the machine's version that ends before a dot, and
    // there is no g++-99.
    workspace("\"gcc99\"", "toolchain gcc99 : gcc { version = \"99\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);  // before the build starts
    std::string e = errors(r);
    EXPECT_NE(e.find("\"gcc99\""), std::string::npos) << e;
    EXPECT_NE(e.find("version 99"), std::string::npos) << e;
    EXPECT_NE(e.find("version " + version), std::string::npos) << e;
    EXPECT_TRUE(r.jobs.empty() || std::none_of(r.jobs.begin(), r.jobs.end(), [](const JobInfo& j) { return j.kind == "cxx.compile"; })) << printed;
}

TEST_F(NamedToolchainTest, DSL023_AVersionThatIsAPrefixNotEndingBeforeADotDoesntMatch) {
    // The machine's major version without its last digit: "1" for 16.1.0.
    if (major.size() < 2) GTEST_SKIP() << "the major version " << major << " has one digit";
    std::string shorter = major.substr(0, major.size() - 1);
    workspace("\"short\"", "toolchain short : gcc { version = \"" + shorter + "\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("\"short\""), std::string::npos) << errors(r);
}

TEST_F(NamedToolchainTest, DSL023_TheDefinitionsDriverReplacesThePathLookup) {
    workspace("\"missing\"", "toolchain missing : gcc { cxx = \"/nonexistent/bin/g++\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("/nonexistent/bin/g++"), std::string::npos) << errors(r) << printed;

    // The machine's own g++, by its path.
    std::string path(gopp::os::Getenv("PATH").view());
    auto gxx = jolt::ident::FindOnPath("g++", path);
    ASSERT_TRUE(gxx);
    workspace("\"mine\"", "toolchain mine : gcc { cxx = \"" + *gxx + "\" }\n");
    r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_S04_AnInheritedVersionIsCheckedWithTheBasesDriver) {
    // gccx inherits the version 99 of its base, which its own driver, the
    // machine's g++, doesn't have.
    std::string path(gopp::os::Getenv("PATH").view());
    auto gxx = jolt::ident::FindOnPath("g++", path);
    ASSERT_TRUE(gxx);
    workspace("\"gccx\"", "toolchain gcc99 : gcc { version = \"99\" }\ntoolchain gccx : gcc99 { cxx = \"" + *gxx + "\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("\"gccx\" of version 99"), std::string::npos) << errors(r);
}

// SANDBOX-001 rule 3: a job's toolchain includes the default library
// directories the compiler reports (-print-search-dirs), which a compile
// reads as clang does to select its GCC installation: a fake clang whose
// compiles and links fail unless they find its crtbegin.o and a file of a
// directory it names through a link and "..".
TEST_F(NamedToolchainTest, SANDBOX001_AJobReadsTheLibraryDirectoriesItsCompilerReports) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    const std::string bin = FakeClangToolchain(Join(Dir(ws), "fakeclang"));
    workspace("\"fake\"", "toolchain fake : clang {\n  cxx = \"" + bin + "/fake-clang++\"\n  cc  = \"" + bin + "/fake-clang\"\n}\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64/app/bin/app")), "fake output\n");
}

// SANDBOX-001 rule 3: a library directory that the compiler names from its
// own, through more than one "..", with a link before a later one, as
// conda's gcc names its sysroot's (<root>/bin/../sysroot/usr/lib/../lib64,
// where usr/lib links to lib64): the job finds its files by that path.
TEST_F(NamedToolchainTest, SANDBOX001_AJobReadsALibraryDirectoryNamedThroughALinkAfterTheFirstDotDot) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    const std::string bin = FakeGccToolchain(Join(Dir(ws), "fakegcc"));
    workspace("\"fake\"", "toolchain fake : gcc {\n  cxx = \"" + bin + "/fake-g++\"\n  cc  = \"" + bin + "/fake-gcc\"\n}\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64/app/bin/app")), "fake output\n");
}

// SANDBOX-001 rule 3: the shared libraries that each binary of the toolchain
// links against include those of gcc's linker plugin, a shared object that
// names no loader and that ld loads, as conda's liblto_plugin.so needs
// libpthread.so.0, which none of its programs does.
TEST_F(NamedToolchainTest, SANDBOX001_ALinkReadsTheLibrariesGccsLinkerPluginNeeds) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    const std::string root = Join(Dir(ws), "fakegcc");
    const std::string bin = FakeGccToolchain(root), needed = Join(root, "needed"), libexec = Join(root, "libexec");
    MkdirAll(needed);
    MkdirAll(libexec);
    WriteFile(Join(root, "src/needed.cpp"), "extern \"C\" int needed() { return 0; }\n");
    WriteFile(Join(root, "src/plugin.cpp"), "extern \"C\" int needed();\nextern \"C\" int onload() { return needed(); }\n");
    WriteFile(Join(root, "src/ld.cpp"), "int main() { return 0; }\n");
    const std::string lib = Join(needed, "libneeded.so"), plugin = Join(libexec, "liblto_plugin.so"), ld = Join(libexec, "ld");
    ASSERT_TRUE(jolt::ident::Output({"g++", "-shared", "-fPIC", Join(root, "src/needed.cpp"), "-o", lib}));
    ASSERT_TRUE(jolt::ident::Output({"g++", "-shared", "-fPIC", Join(root, "src/plugin.cpp"), "-L" + needed, "-lneeded", "-Wl,-rpath," + needed, "-o", plugin}));
    ASSERT_TRUE(jolt::ident::Output({"g++", Join(root, "src/ld.cpp"), "-o", ld}));
    if (!jolt::ident::Interpreter(ld)) GTEST_SKIP() << "the machine's g++ makes no program with an ELF loader";
    WriteFile(Join(root, "lib/gcc/x86_64-linux-gnu/16/plugin-needs"), lib + "\n");
    workspace("\"fake\"", "toolchain fake : gcc {\n  cxx = \"" + bin + "/fake-g++\"\n  cc  = \"" + bin + "/fake-gcc\"\n}\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64/app/bin/app")), "fake output\n");
}

// The machine's clang selects its GCC installation in the sandbox, and so
// finds libstdc++'s headers and library (SANDBOX-001 rule 3).
TEST_F(NamedToolchainTest, SANDBOX001_TheMachinesClangFindsItsGccInstallation) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!IsRegular("/usr/bin/clang++") || !IsRegular("/usr/bin/clang")) GTEST_SKIP() << "there is no /usr/bin/clang++";
    workspace("\"machineclang\"", "toolchain machineclang : clang {\n  cxx = \"/usr/bin/clang++\"\n  cc  = \"/usr/bin/clang\"\n}\n");
    write("app/main.cpp", "#include <iostream>\nint main() { std::cout << \"hello\\n\"; }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, SANDBOX001_S18_AJobOfTheMachinesClangCantLinkAnUndeclaredSystemLibrary) {
    machineToolchainLinksNoUndeclaredSystemLibrary("clang", "/usr/bin/clang++", "/usr/bin/clang");
}

TEST_F(NamedToolchainTest, SANDBOX001_S18_AJobOfTheMachinesGccCantLinkAnUndeclaredSystemLibrary) {
    machineToolchainLinksNoUndeclaredSystemLibrary("gcc", "/usr/bin/g++", "/usr/bin/gcc");
}

TEST_F(NamedToolchainTest, SANDBOX001_S19_AStaticLinkWithTheMachinesGccBuilds) {
    machineToolchainLinksStatically("gcc", "/usr/bin/g++", "/usr/bin/gcc");
}

TEST_F(NamedToolchainTest, SANDBOX001_S19_AStaticLinkWithTheMachinesClangBuilds) {
    machineToolchainLinksStatically("clang", "/usr/bin/clang++", "/usr/bin/clang");
}

// The machine's gcc links against its system's libstdc++.so.6, in
// /usr/lib/x86_64-linux-gnu, which the job can't read otherwise (rule 3).
TEST_F(NamedToolchainTest, SANDBOX001_S30_AJobRunsAProgramBuiltAgainstTheSystemsLibstdcxx) {
    jobRunsADynamicallyLinkedProgram("/usr/bin/g++", "/usr/bin/gcc", "/usr/lib/");
}

// The shell's glibc gcc links against the libstdc++.so.6 of its Nix store
// path, which the program's RUNPATH names.
TEST_F(NamedToolchainTest, SANDBOX001_S30_AJobRunsAProgramBuiltAgainstANixLibstdcxxItsRunpathNames) {
    jobRunsADynamicallyLinkedProgram("x86_64-unknown-linux-gnu-g++", "x86_64-unknown-linux-gnu-gcc", "/nix/store/");
}

// SANDBOX-001 rule 3, S20: the fake clang's static link fails, as its
// library directories hold no libc.a: the toolchain is found all the same,
// and only a job's -static link fails.
TEST_F(NamedToolchainTest, SANDBOX001_S20_AToolchainThatCantLinkStaticallyIsNoError) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    const std::string bin = FakeClangToolchain(Join(Dir(ws), "fakeclang"));
    workspace("\"fake\"", "toolchain fake : clang {\n  cxx = \"" + bin + "/fake-clang++\"\n  cc  = \"" + bin + "/fake-clang\"\n}\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64/app/bin/app")), "fake output\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
    r = run({"app@linux-amd64"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE((errors(r) + printed).find("cannot find -lc"), std::string::npos) << errors(r) << printed;
}

// SANDBOX-001 rule 3, S21: with the machine's clang, a program built with
// -stdlib=libc++ finds libc++'s headers and links with libc++; skipped
// where -stdlib=libc++ doesn't work with it.
TEST_F(NamedToolchainTest, SANDBOX001_S21_ALibcxxProgramWithTheMachinesClangBuilds) {
    if (auto why = machineToolchain("clang", "/usr/bin/clang++", "/usr/bin/clang")) GTEST_SKIP() << *why;
    // As the toolchain's discovery tells.
    const std::string probe = Join(Dir(ws), "libcxx-probe");
    MkdirAll(probe);
    WriteFile(Join(probe, "t.cpp"), "#include <cstddef>\nint main() { return 0; }\n");
    if (!jolt::ident::Output({"/usr/bin/clang++", "-stdlib=libc++", Join(probe, "t.cpp"), "-o", Join(probe, "t")})) {
        GTEST_SKIP() << "-stdlib=libc++ doesn't work with /usr/bin/clang++";
    }
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.flags   = [\"-stdlib=libc++\"]\n"
                            "  cxx.ldflags = [\"-stdlib=libc++\"]\n}\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
    if (OnMacOS) return;  // whose only C++ library it is
    auto needed = jolt::ident::NeededLibraries(Join(ws, ".jolt/out/linux-amd64/app/bin/app"));
    EXPECT_NE(std::find(needed.begin(), needed.end(), "libc++.so.1"), needed.end());
}

// SANDBOX-001 rule 3, S22: a cross toolchain's /usr/<triple>/lib is a
// system library directory, of which a job reads only the toolchain's
// runtime files: a fake cross clang for aarch64, whose library directories
// are its own and /usr/aarch64-linux-gnu/lib, links with crt1.o and libc.so
// there, but not with libz.so there. The build runs in a sandbox of the
// test's own, in which a directory of the test is /usr/aarch64-linux-gnu/lib.
TEST_F(NamedToolchainTest, SANDBOX001_S22_ACrossToolchainsJobCantLinkAnUndeclaredLibraryOfUsrTripleLib) {
    if (OnMacOS) GTEST_SKIP() << "it can't show a directory of the test at /usr/aarch64-linux-gnu/lib there (SANDBOX-001 rule 18)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    const std::string base = Dir(ws);
    const std::string sys = Join(base, "aarch64-sys"), root = Join(base, "fakecross");
    const std::string bin = FakeCrossClangToolchain(root, sys);
    workspace("\"cross\"", "toolchain cross : clang {\n  cxx = \"" + bin + "/fake-cross-clang++\"\n  cc  = \"" + bin + "/fake-cross-clang\"\n}\n");
    MkdirAll(cache);
    auto build = [&]() {
        const std::string outer = Join(base, "outer");
        RemoveAll(outer);
        for (const char* d : {"tmp", "home", "scratch"}) MkdirAll(Join(outer, d));
        jolt::sandbox::Spec s;
        s.argv = Helper({"session", ws, cache, "app@linux-amd64"});
        s.env = {{"PATH", bin}, {"HOME", Join(outer, "home")}, {"TMPDIR", Join(outer, "tmp")}, {"LANG", "C.UTF-8"}, {"TZ", "UTC"}};
        s.cwd = ws;
        s.mounts = HelperMounts();
        s.mounts.push_back(jolt::sandbox::Mount{ws, true});
        s.mounts.push_back(jolt::sandbox::Mount{cache, true});
        s.mounts.push_back(jolt::sandbox::Mount{root, false});
        s.mounts.push_back(jolt::sandbox::Mount{sys, false, FakeCrossLibDir});
        s.tmp = Join(outer, "tmp");
        s.home = Join(outer, "home");
        s.scratch = Join(outer, "scratch");
        return jolt::sandbox::Run(s);
    };
    // -lz, which the link would find in /usr/aarch64-linux-gnu/lib outside
    // the job's sandbox.
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.libs    = [\"z\"]\n}\n");
    auto r = build();
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_NE(r.exit_code, 0) << r.output;
    EXPECT_NE(r.output.find("cannot find -lz"), std::string::npos) << r.output;
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    r = build();
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64/app/bin/app")), "fake output\n");
}

TEST_F(NamedToolchainTest, SANDBOX001_S23_AMachineClangToolchainLinksWithTheMachinesLdInsideANixShell) {
    machineToolchainLinksWithItsOwnLd("clang", "/usr/bin/clang++", "/usr/bin/clang");
}

TEST_F(NamedToolchainTest, SANDBOX001_S23_AMachineGccToolchainLinksWithTheMachinesLdInsideANixShell) {
    machineToolchainLinksWithItsOwnLd("gcc", "/usr/bin/g++", "/usr/bin/gcc");
}

TEST_F(NamedToolchainTest, SANDBOX001_AMachineGccToolchainsJobPathHoldsNoLibraryDirectory) {
    machineToolchainsJobPathHoldsNoLibraryDirectory("gcc", "/usr/bin/g++", "/usr/bin/gcc");
}

TEST_F(NamedToolchainTest, SANDBOX001_AMachineClangToolchainsJobPathHoldsNoLibraryDirectory) {
    machineToolchainsJobPathHoldsNoLibraryDirectory("clang", "/usr/bin/clang++", "/usr/bin/clang");
}

// ---- IDENT-003: a toolchain's discovery kept between runs, with a fake
// clang whose drivers log each run (sandbox/helper.hpp): its as and ld in
// <root>/libexec, its second program directory.

namespace {

class KeptDiscoveryTest : public NamedToolchainTest {
protected:
    std::string root, bin, log;
    SessionResult first;

    void SetUp() override {
        NamedToolchainTest::SetUp();
        if (IsSkipped()) return;
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        root = Join(Dir(ws), "tc");
        bin = FakeLoggedClangToolchain(root);
        log = Join(root, "drivers.log");
        workspace("\"logged\"", "toolchain logged : clang {\n  cxx = \"" + bin + "/logged-clang++\"\n  cc  = \"" + bin + "/logged-clang\"\n}\n");
        first = run({"app@linux-amd64"});
        ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
        ASSERT_TRUE(discovered()) << ReadFile(log);
        WriteFile(log, "");
    }
    // Whether the drivers ran to discover the toolchain since the log was
    // emptied: its version is asked first.
    bool discovered() { return ReadFile(log).find("-dumpversion") != std::string::npos; }
    static std::vector<std::string> fingerprints(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.insert(out.end(), i.fingerprints.begin(), i.fingerprints.end());
        return out;
    }
    // Every job of the build found in the cache under the fingerprint it had
    // in the first build: none executed (ENGINE-004).
    void foundInCache(const SessionResult& r) {
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        for (const auto& j : r.jobs) {
            EXPECT_TRUE(j.kind == "parse" || j.kind == "discover" || j.kind == "request" || j.kind == "instantiate" || j.kind == "lookup" ||
                        j.kind == "fetch")
                << j.kind << " " << j.name;
        }
        EXPECT_FALSE(fingerprints(first).empty());
        EXPECT_EQ(fingerprints(r), fingerprints(first));
    }
    // What the local cache keeps of the toolchains it discovered.
    std::string kept() {
        std::string all;
        for (const auto& e : ReadDirNames(Join(cache, "toolchain-specs"))) all += ReadFile(Join(cache, "toolchain-specs", e));
        return all;
    }
};

}  // namespace

TEST_F(KeptDiscoveryTest, IDENT003_S01_ASecondBuildWithAnUnchangedToolchainRunsNoneOfItsDrivers) {
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(ReadFile(log), "");
    foundInCache(r);
}

TEST_F(KeptDiscoveryTest, IDENT003_S02_AReplacedDriverIsDiscoveredAgain) {
    // The driver, a symbolic link, made again with the same target: its
    // content is the same, its modification time isn't.
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    const std::string driver = Join(bin, "logged-clang++");
    const std::string target = Readlink(driver);
    ASSERT_FALSE(target.empty());
    Remove(driver);
    Symlink(target, driver);
    auto r = run({"app@linux-amd64"});
    EXPECT_TRUE(discovered()) << ReadFile(log);
    foundInCache(r);
}

TEST_F(KeptDiscoveryTest, IDENT003_S03_AReplacedAssemblerIsDiscoveredAgain) {
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    const std::string as = Join(root, "libexec", "as");
    Remove(as);
    WriteFile(as, "another as\n", 0777);
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(discovered()) << ReadFile(log);
}

TEST_F(KeptDiscoveryTest, IDENT003_S04_AProgramAddedToADirectoryDiscoverySearchedIsNoticed) {
    ASSERT_EQ(kept().find(Join(bin, "ld")), std::string::npos);
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    // In <root>/bin, which the driver's program directories hold before
    // <root>/libexec, where the ld it ran is.
    WriteFile(Join(bin, "ld"), "another ld\n", 0777);
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(discovered()) << ReadFile(log);
    // The toolchain's identity covers it: the kept discovery names it, and
    // the jobs' fingerprints changed.
    EXPECT_NE(kept().find(Join(bin, "ld")), std::string::npos);
    EXPECT_NE(fingerprints(r), fingerprints(first));
}

TEST_F(KeptDiscoveryTest, IDENT003_S05_AChangedPathIsDiscoveredAgain) {
    const std::string path(gopp::os::Getenv("PATH").view());
    gopp::os::Setenv("PATH", "/usr/local/bin:" + path);
    auto r = run({"app@linux-amd64"});
    gopp::os::Setenv("PATH", path);
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(discovered()) << ReadFile(log);
}

TEST_F(KeptDiscoveryTest, IDENT003_S06_ProbeToolchainsDiscoversAgainThoughNothingChanged) {
    probeToolchains = true;
    auto r = run({"app@linux-amd64"});
    probeToolchains = false;
    EXPECT_TRUE(discovered()) << ReadFile(log);
    foundInCache(r);
    // And keeps what it found: the next build runs no driver.
    WriteFile(log, "");
    foundInCache(run({"app@linux-amd64"}));
    EXPECT_EQ(ReadFile(log), "");
}

// A Nix shell's g++, with only store directories on PATH: its discovery is
// kept and used while its store paths exist (IDENT-003 rule 3).
TEST_F(NamedToolchainTest, IDENT003_S07_ANixToolchainIsReusedWhileItsStorePathsExist) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto gxx = OnPath("g++");
    if (!gxx || !Canonical(*gxx).starts_with("/nix/store/")) GTEST_SKIP() << "the g++ on PATH isn't a Nix shell's";
    const std::string path(gopp::os::Getenv("PATH").view());
    std::string store;
    for (std::size_t a = 0; a <= path.size();) {
        std::size_t c = path.find(':', a);
        if (c == std::string::npos) c = path.size();
        if (const std::string d = path.substr(a, c - a); d.starts_with("/nix/store/")) store += (store.empty() ? "" : ":") + d;
        a = c + 1;
    }
    gopp::os::Setenv("PATH", store);
    workspace("\"nixgcc\"", "toolchain nixgcc : gcc {\n  cxx = \"g++\"\n  cc  = \"gcc\"\n}\n");
    auto r = run({"app@linux-amd64"});
    const std::uint64_t before = jolt::ident::ToolchainDiscoveries();
    auto again = run({"app@linux-amd64"});
    const std::uint64_t after = jolt::ident::ToolchainDiscoveries();
    gopp::os::Setenv("PATH", path);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(after, before) << "the toolchain's drivers ran again";
    EXPECT_EQ(program(), "hello\n");
}
