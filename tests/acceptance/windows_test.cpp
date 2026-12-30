// End to end on a Windows machine (docs/windows-port.md, milestone 3): a C++
// task built with mingw's g++ on PATH for a configuration whose os is
// windows (DSL-005, CXX-004), in the Windows sandbox (ADR-0008), and the
// program it links run. It needs a Windows that has AppContainers and job
// objects, so under wine it skips with sandbox::Unavailable()'s reason, and
// without a g++ on PATH it skips saying so. On Linux it skips: Linux's
// builds are the other acceptance tests'.
#include "engine/session.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

#include <gtest/gtest.h>

#include <string>

using namespace jolt::engine;
using namespace jolt::testing;

TEST(WindowsBuild, CXX004_ACxxProgramBuildsWithMingwAndRunsOnWindows) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux's C++ builds are tested by the other acceptance tests";
#else
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!jolt::ident::FindOnPath("g++", std::string(gopp::os::Getenv("PATH").view()))) GTEST_SKIP() << "no mingw g++ on PATH";
    std::string home(gopp::os::Getenv("USERPROFILE").view());
    const std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "windows-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(base);
    const std::string ws = Join(base, "ws");
    WriteFile(Join(ws, "jolt.workspace"), "workspace {\n  default_config = windows-amd64-gcc\n}\n\nconfig windows-amd64-gcc {\n  os        = \"windows\"\n"
                                          "  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    WriteFile(Join(ws, "app/main.cpp"), "#include <cstdio>\nint main() { std::printf(\"hello\\n\"); }\n");
    std::string printed;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"app"};
    o.cache_dir = Join(base, "cache");
    o.run_jobs = true;
    o.print = [&printed](const std::string& s) { printed += s; };
    SessionResult r = RunSession(o);
    std::string errors;
    for (const auto& e : r.errors) errors += e + "\n";
    EXPECT_EQ(r.exit_code, 0) << errors << printed;
    auto out = jolt::ident::Output({Join(ws, ".jolt/out/windows-amd64-gcc/app/bin/app.exe")});
    RemoveAll(base);
    ASSERT_TRUE(out) << printed;
    std::string text = *out;
    std::erase(text, '\r');
    EXPECT_EQ(text, "hello\n");
#endif
}

// The directories above what a job reads are entered by it while it runs,
// and have their access as before when it has ended: a protected DACL, as a
// home directory's, is still protected (ADR-0008, "Windows (partial)").
TEST(WindowsBuild, SANDBOX001_TheDirectoriesAboveAJobsFilesKeepTheirAccess) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: ACLs are Windows'";
#else
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    namespace windows = gopp::windows;
    std::string home(gopp::os::Getenv("USERPROFILE").view());
    const std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "acl-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(base);
    WriteFile(Join(base, "own/dir/in.txt"), "in\n");
    MkdirAll(Join(base, "tmp"));
    MkdirAll(Join(base, "home"));
    auto sddl = [](const std::string& path) {
        auto [sd, err] = windows::GetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_, windows::DACL_SECURITY_INFORMATION_);
        if (err) return std::string("error: ") + err->Error().str();
        // Without AI, that the entries came by automatic inheritance, which
        // Windows drops from a DACL set through a handle; the entries say
        // themselves whether they are inherited (ID).
        std::string s = sd->String().str();
        if (auto at = s.find("AI("); at != std::string::npos && at < s.find('(')) s.erase(at, 2);
        return s;
    };
    const std::string own = Join(base, "own");
    {
        auto [sd, err] = windows::GetNamedSecurityInfo(own, windows::SE_FILE_OBJECT_, windows::DACL_SECURITY_INFORMATION_);
        ASSERT_FALSE(err);
        auto [dacl, def, derr] = sd->DACL();
        (void)def;
        ASSERT_FALSE(derr);
        ASSERT_FALSE(windows::SetNamedSecurityInfo(own, windows::SE_FILE_OBJECT_,
                                                   windows::DACL_SECURITY_INFORMATION_ | windows::PROTECTED_DACL_SECURITY_INFORMATION_, nullptr,
                                                   nullptr, dacl, nullptr));
    }
    const std::string before = sddl(own), dirBefore = sddl(Join(own, "dir")), baseBefore = sddl(base);
    ASSERT_TRUE(before.starts_with("D:P")) << before;
    jolt::sandbox::Spec spec;
    const std::string root(gopp::os::Getenv("SystemRoot").view());
    spec.argv = {root + "\\System32\\cmd.exe", "/d", "/c", "exit", "0"};
    spec.env = {{"SystemRoot", root}, {"PATH", root + "\\System32"}};
    spec.cwd = own;
    spec.mounts = {{Join(own, "dir/in.txt"), false}};
    spec.tmp = Join(base, "tmp");
    spec.home = Join(base, "home");
    spec.watched = {base};
    auto r = jolt::sandbox::Run(spec);
    EXPECT_FALSE(r.error) << r.error.value_or("");
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(sddl(own), before);
    EXPECT_EQ(sddl(Join(own, "dir")), dirBefore);
    EXPECT_EQ(sddl(base), baseBefore);
    RemoveAll(base);
#endif
}

// A rule of a workspace runs a command line with cmd.exe, Windows' own
// shell, as a host program (DSL-015): sh isn't part of Windows.
TEST(WindowsBuild, DSL015_ARuleRunsCmdInTheSandbox) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: cmd.exe is Windows' shell";
#else
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    std::string home(gopp::os::Getenv("USERPROFILE").view());
    const std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "cmd-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(base);
    const std::string ws = Join(base, "ws");
    WriteFile(Join(ws, "jolt.workspace"), "workspace {\n  default_config = w\n  rules          = \"rules\"\n}\n\nconfig w {\n  os        = \"windows\"\n"
                                          "  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    WriteFile(Join(ws, "rules/hello.rules"), "host cmd\n\nrule hello {\n  use host.cmd\n  job {\n    outputs = [\"hello.txt\"]\n"
                                             "    run     = [\"${host.cmd}\", \"/d\", \"/c\", \"echo\", \"hello>${out}/hello.txt\"]\n  }\n"
                                             "  export file {\n    files = outputs(\".txt\")\n  }\n}\n");
    WriteFile(Join(ws, "t/jolt.build"), "task t {\n  use rule.hello\n}\n");
    std::string printed;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"t"};
    o.cache_dir = Join(base, "cache");
    o.run_jobs = true;
    o.print = [&printed](const std::string& s) { printed += s; };
    SessionResult r = RunSession(o);
    std::string errors;
    for (const auto& e : r.errors) errors += e + "\n";
    EXPECT_EQ(r.exit_code, 0) << errors << printed;
    EXPECT_EQ(jolt::testing::ReadFile(Join(ws, ".jolt/out/w/t/file/hello.txt")), "hello\r\n");
    RemoveAll(base);
#endif
}

// The rules that build with other tools than Jolt's own C/C++ jobs, each on
// a small project on Windows: with the tools on PATH, whose tests skip
// without them. What they check is that the rule works there; its
// requirement's scenarios are its other tests'.
class WindowsRules : public WorkspaceTest {
protected:
    void SetUp() override {
#if !defined(_WIN32)
        GTEST_SKIP() << "Windows only: the rules' other tests are Linux's";
#endif
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        makeWorkspace("winrules-");
        MkdirAll(Join(ws, "rules"));
        workspace("\"gcc\"");
    }
    void TearDown() override {
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
    }

    void workspace(const std::string& toolchain, const std::string& more = "") {
        write("jolt.workspace", "workspace {\n  default_config = w\n  rules          = \"rules\"\n}\n\nconfig w {\n  os        = \"windows\"\n"
                                "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n" + more + "}\n");
    }
    // What a program of the build prints, without the carriage returns; an
    // explanation if it can't be run.
    std::string output(const std::string& rel, std::vector<std::string> args = {}) {
        args.insert(args.begin(), Join(ws, ".jolt/out/w", rel));
        auto out = jolt::ident::Output(args);
        std::string s = out ? *out : "(can't run " + args[0] + ")";
        std::erase(s, '\r');
        return s;
    }
    // The first number of what a program prints, as 21 of "javac 21.0.4".
    static std::string major(const std::vector<std::string>& argv) {
        jolt::ident::OutputOptions o;
        o.with_stderr = true;
        const std::string s = jolt::ident::Output(argv, o).value_or("");
        const auto at = s.find_first_of("0123456789");
        return at == std::string::npos ? std::string() : s.substr(at, s.find_first_not_of("0123456789", at) - at);
    }
};

#define JOLT_NEEDS(...)                                                                    \
    for (const char* program : {__VA_ARGS__}) {                                            \
        if (!OnPath(program)) GTEST_SKIP() << program << " isn't on PATH";                 \
    }

const char* const shapesC = "#include \"shapes.h\"\nint area(int a) { return a * a; }\n";
const char* const shapesH = "#pragma once\nint area(int a);\n";
const char* const shapesMain = "#include <stdio.h>\n#include \"shapes.h\"\nint main(void) { printf(\"%d\\n\", area(3)); }\n";

// A CMake project with a generated source, whose installed library a C++
// task links (CMAKE-001).
TEST_F(WindowsRules, CMAKE001_ACMakeProjectIsBuiltAndLinked) {
    JOLT_NEEDS("cmake", "ninja", "g++");
    write("shapes/CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.20)\nproject(shapes C)\n"
          "add_custom_command(OUTPUT three.c COMMAND ${CMAKE_COMMAND} -E echo \"int three(void) { return 3; }\" > three.c)\n"
          "add_library(shapes shapes.c ${CMAKE_CURRENT_BINARY_DIR}/three.c)\ntarget_include_directories(shapes PUBLIC .)\n"
          "add_executable(info main.c)\ntarget_link_libraries(info shapes)\n"
          "install(TARGETS shapes info ARCHIVE DESTINATION lib RUNTIME DESTINATION bin)\ninstall(FILES shapes.h DESTINATION include)\n");
    write("shapes/shapes.c", shapesC);
    write("shapes/shapes.h", shapesH);
    write("shapes/main.c", shapesMain);
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [shapes]\n  cxx.sources = [\"main.c\"]\n}\n");
    write("app/main.c", "#include <shapes.h>\nint three(void);\nint main(void) { return area(three()) == 9 ? 0 : 1; }\n");
    // A job for each edge of its Ninja graph, or one for the project.
    for (const char* opaque : {"false", "true"}) {
        SCOPED_TRACE(opaque);
        write("shapes/jolt.build", "task shapes {\n  use rule.cmake\n  cmake.libs     = [\"shapes\"]\n  cmake.programs = [\"info\"]\n  cmake.opaque   = " +
                                       std::string(opaque) + "\n}\n");
        auto r = run({"app"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(printed.find("cmake.edge CMakeFiles/shapes.dir/shapes.c.obj") != std::string::npos, opaque == std::string("false")) << printed;
        // The programs of an edge are the toolchain's and the host's, not
        // this machine's paths of them (CMAKE-002 rule 5).
        std::string edges;
        (void)gopp::filepath::WalkDir(Join(ws, "..", "cache"), [&](gopp::string p, auto, gopp::error) -> gopp::error {
            if (p.str().ends_with("cmake.edges")) edges += jolt::testing::ReadFile(p.str());
            return nullptr;
        });
        EXPECT_NE(edges.find("host.cmake"), std::string::npos) << edges;
        EXPECT_NE(edges.find("toolchain.ar"), std::string::npos) << edges;
        for (const char* path : {"\\cmake.exe", "/cmake.exe", "ar.exe", "gcc.exe"}) EXPECT_EQ(edges.find(path), std::string::npos) << path << " in " << edges;
        EXPECT_EQ(output("app/bin/app.exe"), "");
        EXPECT_EQ(run({"app"}).exit_code, 0);
        EXPECT_EQ(printed.find("cxx.link"), std::string::npos) << printed;  // from the cache
    }
    // A header that changes compiles again what includes it, and no more.
    write("shapes/jolt.build", "task shapes {\n  use rule.cmake\n  cmake.libs     = [\"shapes\"]\n  cmake.programs = [\"info\"]\n}\n");
    write("shapes/shapes.h", std::string(shapesH) + "int more(void);\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("shapes.c.obj"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("three.c.obj"), std::string::npos) << printed;
}

// The same with Meson (MESON-001).
TEST_F(WindowsRules, MESON001_AMesonProjectIsBuiltAndLinked) {
    JOLT_NEEDS("meson", "ninja", "g++");
    write("shapes/meson.build", "project('shapes', 'c')\nlib = static_library('shapes', 'shapes.c', install: true)\ninstall_headers('shapes.h')\n"
                                "executable('info', 'main.c', link_with: lib, install: true)\n");
    write("shapes/shapes.c", shapesC);
    write("shapes/shapes.h", shapesH);
    write("shapes/main.c", shapesMain);
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [shapes]\n  cxx.sources = [\"main.c\"]\n}\n");
    write("app/main.c", "#include <shapes.h>\nint main(void) { return area(3) == 9 ? 0 : 1; }\n");
    for (const char* opaque : {"false", "true"}) {
        SCOPED_TRACE(opaque);
        write("shapes/jolt.build", "task shapes {\n  use rule.meson\n  meson.libs   = [\"shapes\"]\n  meson.opaque = " + std::string(opaque) + "\n}\n");
        auto r = run({"app"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(printed.find("meson.edge") != std::string::npos, opaque == std::string("false")) << printed;
        EXPECT_EQ(output("app/bin/app.exe"), "");
    }
}

// The compiles of a CMake project's edges in compile_commands.json, with
// paths that exist outside a job (IDE-002).
TEST_F(WindowsRules, IDE002_ACMakeProjectsCompilesAreInTheDatabase) {
    JOLT_NEEDS("cmake", "ninja", "gcc");
    write("shapes/jolt.build", "task shapes {\n  use rule.cmake\n  cmake.libs = [\"shapes\"]\n}\n");
    write("shapes/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(shapes C)\nadd_library(shapes shapes.c)\n"
                                   "target_include_directories(shapes PUBLIC inc)\ninstall(TARGETS shapes)\n");
    write("shapes/shapes.c", shapesC);
    write("shapes/inc/shapes.h", shapesH);
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"shapes"};
    o.cache_dir = cache;
    o.print = [this](const std::string& s) { printed += s; };
    o.compdb = "";
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = jolt::testing::ReadFile(Join(ws, "compile_commands.json"));
    EXPECT_NE(db.find("ws/shapes/shapes.c"), std::string::npos) << db;
    EXPECT_NE(db.find("ws/shapes/inc"), std::string::npos) << db;
    EXPECT_EQ(db.find("J:"), std::string::npos) << db;
    EXPECT_EQ(db.find("/jolt/src"), std::string::npos) << db;
}

// Programs that other tasks build, as the tools of a job: one of
// rule.cxx.executable and one that a CMake project installs (DSL-008,
// CMAKE-001 rule 9).
TEST_F(WindowsRules, DSL008_AProgramOfATaskIsAJobsTool) {
    JOLT_NEEDS("cmake", "ninja", "gcc");
    const std::string program = "#include <stdio.h>\nint main(int argc, char** argv) {\n  FILE* f = fopen(argv[1], \"wb\");\n"
                                "  if (!f) return 1;\n  fputs(NAME, f);\n  return fclose(f);\n}\n";
    write("hello/jolt.build", "task hello {\n  use rule.cxx.executable\n  cxx.sources = [\"hello.c\"]\n}\n");
    write("hello/hello.c", "#define NAME \"hello\"\n" + program);
    write("bye/jolt.build", "task bye {\n  use rule.cmake\n  cmake.programs = [\"bye\"]\n}\n");
    write("bye/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(bye C)\nadd_executable(bye bye.c)\ninstall(TARGETS bye)\n");
    write("bye/bye.c", "#define NAME \"bye\"\n" + program);
    write("rules/greet.rules", "rule greet {\n  tool hello = task hello@exec\n  tool bye = task bye@exec\n"
                               "  job {\n    outputs = [\"hello.txt\"]\n    run     = [\"${hello}\", \"${out}/hello.txt\"]\n  }\n"
                               "  job {\n    outputs = [\"bye.txt\"]\n    run     = [\"${bye}\", \"${out}/bye.txt\"]\n  }\n"
                               "  export text {\n    files = outputs(\".txt\")\n  }\n}\n");
    write("greet/jolt.build", "task greet {\n  use rule.greet\n}\n");
    auto r = run({"greet"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::testing::ReadFile(Join(ws, ".jolt/out/w/greet/text/hello.txt")), "hello");
    EXPECT_EQ(jolt::testing::ReadFile(Join(ws, ".jolt/out/w/greet/text/bye.txt")), "bye");
}

// The tests of a CMake project, a job each, and in one job; one that fails
// is named (CMAKE-003).
TEST_F(WindowsRules, CMAKE003_ACMakeProjectsTestsAreRun) {
    JOLT_NEEDS("cmake", "ctest", "ninja", "gcc");
    write("shapes/CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.20)\nproject(shapes C)\nenable_testing()\nadd_executable(t t.c)\n"
          "add_test(NAME passes COMMAND t ${CMAKE_CURRENT_SOURCE_DIR}/data.txt)\n"
          "add_test(NAME needs_env COMMAND t ${CMAKE_CURRENT_SOURCE_DIR}/data.txt env)\nset_tests_properties(needs_env PROPERTIES ENVIRONMENT WANTED=yes)\n"
          "add_test(NAME fails COMMAND t ${CMAKE_CURRENT_SOURCE_DIR}/none.txt)\n");
    write("shapes/t.c", "#include <stdio.h>\n#include <stdlib.h>\nint main(int n, char** a) {\n  if (n > 2 && !getenv(\"WANTED\")) return 2;\n"
                        "  return n > 1 && fopen(a[1], \"r\") ? 0 : 1;\n}\n");
    write("shapes/data.txt", "x\n");
    for (const char* each : {"true", "false"}) {
        SCOPED_TRACE(each);
        auto recipe = [&](const std::string& excluded) {
            write("shapes/jolt.build", "task shapes {\n  use rule.cmake\n  use rule.cmake.test {\n    test_per_test      = " + std::string(each) +
                                           "\n    test_exclude_regex = \"" + excluded + "\"\n  }\n}\n");
        };
        recipe("^fails$");
        auto r = run({"shapes"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(printed.find("cmake.test needs_env") != std::string::npos, each == std::string("true")) << printed;
        recipe("^needs_env$");
        r = run({"shapes"});
        EXPECT_NE(r.exit_code, 0);
        EXPECT_NE(errors(r).find("fails"), std::string::npos) << errors(r);
    }
}

// The same with Meson (MESON-003).
TEST_F(WindowsRules, MESON003_AMesonProjectsTestsAreRun) {
    JOLT_NEEDS("meson", "ninja", "gcc");
    write("shapes/meson.build", "project('shapes', 'c')\nt = executable('t', 't.c')\ntest('passes', t, args: files('data.txt'))\n"
                                "test('inverted', t, args: ['none.txt'], should_fail: true)\ntest('fails', t, args: ['none.txt'], suite: 'bad')\n");
    write("shapes/t.c", "#include <stdio.h>\nint main(int n, char** a) { return n > 1 && fopen(a[1], \"r\") ? 0 : 1; }\n");
    write("shapes/data.txt", "x\n");
    for (const char* each : {"true", "false"}) {
        SCOPED_TRACE(each);
        auto recipe = [&](const std::string& excluded) {
            write("shapes/jolt.build", "task shapes {\n  use rule.meson\n  use rule.meson.test {\n    test_per_test       = " + std::string(each) +
                                           "\n    test_exclude_suites = [" + excluded + "]\n  }\n}\n");
        };
        recipe("\"bad\"");
        auto r = run({"shapes"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(printed.find("meson.test inverted") != std::string::npos, each == std::string("true")) << printed;
        recipe("");
        r = run({"shapes"});
        EXPECT_NE(r.exit_code, 0);
        EXPECT_NE(errors(r).find("fails"), std::string::npos) << errors(r);
    }
}

// A Ninja file's edges, a job each, with a source in the directory above the
// build directory and a header the depfile names (NINJA-001).
TEST_F(WindowsRules, NINJA001_ANinjaFilesEdgesAreJobs) {
    JOLT_NEEDS("gcc", "ninja");
    for (const char* opaque : {"false", "true"}) {
        SCOPED_TRACE(opaque);
        // The opaque job sees what lies below the build directory (NINJA-001
        // rule 13): the package's directory is it.
        const std::string dir = opaque == std::string("true") ? "" : "build/";
        write("p/jolt.build", "task p {\n  use rule.ninja {\n    file   = \"" + dir + "build.ninja\"\n    opaque = " + opaque + "\n  }\n}\n");
        write("p/" + dir + "build.ninja", "rule cc\n  command = gcc -MMD -MF $out.d -c $in -o $out\n  deps = gcc\n  depfile = $out.d\n"
                                     "rule link\n  command = gcc $in -o $out\n"
                                     "build main.o: cc " + std::string(dir.empty() ? "build/" : "") + "main.c\nbuild obj/shapes.o: cc " + (dir.empty() ? "" : "../") + "shapes.c\nbuild p.exe: link main.o obj/shapes.o\n");
        write("p/build/main.c", "#include <stdio.h>\n#include \"../shapes.h\"\nint main(void) { printf(\"%d\\n\", area(3)); }\n");
        write("p/shapes.c", shapesC);
        write("p/shapes.h", shapesH);
        auto r = run({"p"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    }
}

// A program of a Go module and its tests (GO-001, GO-002).
TEST_F(WindowsRules, GO001_AGoProgramIsBuiltAndTested) {
    JOLT_NEEDS("go");
    workspace("[\"gcc\", \"go\"]");
    write("hello/jolt.build", "task hello {\n  use rule.go.executable\n}\n\ntask hello.test {\n  use rule.go.test\n}\n");
    write("hello/go.mod", "module example.com/hello\n\ngo 1.21\n");
    write("hello/go.sum", "");
    write("hello/main.go", "package main\n\nimport (\n\t\"fmt\"\n\n\t\"example.com/hello/words\"\n)\n\nfunc main() { fmt.Println(words.Hello()) }\n");
    write("hello/words/words.go", "package words\n\nfunc Hello() string { return \"hello\" }\n");
    write("hello/words/words_test.go", "package words\n\nimport \"testing\"\n\nfunc TestHello(t *testing.T) {\n\tif Hello() != \"hello\" {\n\t\tt.Fatal(Hello())\n\t}\n}\n");
    auto r = run({"hello", "hello.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(output("hello/bin/hello.exe"), "hello\n");
}

// A Cargo package without dependencies, and its tests (RUST-001, RUST-002).
TEST_F(WindowsRules, RUST001_ACargoPackageIsBuiltAndTested) {
    JOLT_NEEDS("rustc", "cargo");
    // rustc's Windows installer builds for msvc, whose link.exe links.
    workspace("[\"msvc\", \"rust\"]");
    write("tool/jolt.build", "task tool {\n  use rule.rust.executable\n}\n\ntask tool.test {\n  use rule.rust.test\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 3\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/src/main.rs", "fn hello() -> &'static str { \"hello\" }\nfn main() { println!(\"{}\", hello()); }\n"
                              "#[test]\nfn says_hello() { assert_eq!(hello(), \"hello\"); }\n");
    auto r = run({"tool", "tool.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(output("tool/bin/tool.exe"), "hello\n");
}

// A Zig program (ZIG-001).
TEST_F(WindowsRules, ZIG001_AZigProgramIsBuiltAndTested) {
    JOLT_NEEDS("zig");
    workspace("[\"gcc\", \"zig\"]");
    write("hello/jolt.build", "task hello {\n  use rule.zig.executable { name = \"hello\" }\n}\n\ntask hello.test {\n  use rule.zig.test\n}\n");
    write("hello/main.zig", "const std = @import(\"std\");\n\npub fn main() void {\n    std.debug.print(\"hello\\n\", .{});\n}\n\n"
                            "test \"adds\" {\n    try std.testing.expect(1 + 1 == 2);\n}\n");
    auto r = run({"hello", "hello.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/w/hello/bin/hello.exe")));
}

// A Java library and a program that uses it, whose launcher runs (JAVA-003).
TEST_F(WindowsRules, JAVA003_AJavaProgramIsBuiltAndRuns) {
    JOLT_NEEDS("javac");
    workspace("[\"gcc\", \"jdk\"]");
    write("rules/java.rules", "toolchain jdk : java {\n  version = \"" + major({*OnPath("javac"), "-version"}) + "\"\n}\n");
    write("text/jolt.build", "task text {\n  use rule.java.library { sources = [\"src/Words.java\"] }\n}\n");
    write("text/src/Words.java", "package text;\n\npublic final class Words {\n  public static String hello() { return \"hello\"; }\n}\n");
    write("greeter/jolt.build", "task greeter {\n  requires = [text]\n  use rule.java.executable {\n    sources    = [\"src/Main.java\"]\n    main_class = \"greeter.Main\"\n  }\n}\n");
    write("greeter/src/Main.java", "package greeter;\n\npublic final class Main {\n  public static void main(String[] args) { System.out.println(text.Words.hello()); }\n}\n");
    auto r = run({"greeter"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string files;
    for (const auto& f : WalkTree(Join(ws, ".jolt/out/w/greeter"))) files += f + "\n";
    EXPECT_EQ(output("greeter/bin/greeter.cmd"), "hello\n") << files;
}

// A C# library and a program that uses it (DOTNET-003).
TEST_F(WindowsRules, DOTNET003_ACsharpProgramIsBuiltAndRuns) {
    JOLT_NEEDS("dotnet");
    const std::string sdk = major({*OnPath("dotnet"), "--version"});
    workspace("[\"gcc\", \"net\"]");
    write("rules/dotnet.rules", "toolchain net : dotnet {\n  version          = \"" + sdk + "\"\n  target_framework = \"net" + sdk + ".0\"\n}\n");
    write("text/jolt.build", "task text {\n  use rule.dotnet.library { sources = [\"Words.cs\"] }\n}\n");
    write("text/Words.cs", "namespace Text { public static class Words { public static string Hello => \"hello\"; } }\n");
    write("greeter/jolt.build", "task greeter {\n  requires = [text]\n  use rule.dotnet.executable { sources = [\"Program.cs\"] }\n}\n");
    write("greeter/Program.cs", "public static class Program { public static void Main() => System.Console.WriteLine(Text.Words.Hello); }\n");
    auto r = run({"greeter"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string files;
    for (const auto& f : WalkTree(Join(ws, ".jolt/out/w/greeter"))) files += f + "\n";
    EXPECT_EQ(output("greeter/bin/greeter.cmd"), "hello\n") << files;
}

// An npm package's script and its tests, without dependencies (NODE-002,
// NODE-003).
TEST_F(WindowsRules, NODE002_AnNpmScriptRuns) {
    JOLT_NEEDS("node", "npm");
    workspace("[\"gcc\", \"node\"]");
    write("web/jolt.build", "task web {\n  use rule.npm.run {\n    script  = \"build\"\n    outputs = [\"dist/\"]\n  }\n}\n\ntask web.test {\n  use rule.npm.test {\n    use preset.npm.node_test\n  }\n}\n");
    write("web/package.json", "{\"name\": \"web\", \"version\": \"1.0.0\", \"scripts\": {\"build\": \"node build.js\", \"test\": \"node --test\"}}\n");
    write("web/package-lock.json", "{\n  \"name\": \"web\",\n  \"version\": \"1.0.0\",\n  \"lockfileVersion\": 3,\n  \"requires\": true,\n  \"packages\": {\n"
                                   "    \"\": {\"name\": \"web\", \"version\": \"1.0.0\"}\n  }\n}\n");
    write("web/build.js", "const fs = require('fs');\nfs.mkdirSync('dist');\nfs.writeFileSync('dist/app.js', fs.readFileSync('src/main.js', 'utf8'));\n");
    write("web/src/main.js", "console.log('hello');\n");
    write("web/src/main.test.js", "const test = require('node:test');\ntest('adds', () => { if (1 + 1 !== 2) throw new Error(); });\n");
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    r = run({"web.test"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

// Inline Python of a rule (DSL-013).
TEST_F(WindowsRules, DSL013_InlinePythonRuns) {
    JOLT_NEEDS("python3");
    write("rules/gen.rules", "rule gen {\n  job {\n    outputs = [\"out.txt\"]\n    run     = python { open(outputs[0], \"w\").write(\"hello\\n\") }\n"
                             "  }\n  export gen { files = outputs(\".txt\") }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.gen\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

// A program split from its debug information (CXX-015), and a file of a
// long name embedded (CXX-014).
TEST_F(WindowsRules, CXX015_DebugInformationIsSplitFromTheProgram) {
    JOLT_NEEDS("g++");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"main.cpp\"]\n  cxx.split_debug = true\n}\n");
    write("app/main.cpp", "#include <cstdio>\nint main() { std::puts(\"hello\"); }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(output("app/bin/app.exe"), "hello\n");
}
