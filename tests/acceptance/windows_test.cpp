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

#include <gopp/os.hpp>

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
    WriteFile(Join(ws, "jolt.workspace"), "workspace {\n  default_config = w\n  rules = \"rules\"\n}\n\nconfig w {\n  os        = \"windows\"\n"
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
