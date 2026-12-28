// Tests of the jolt command line (ADR-0011).
#include "cli/build.hpp"
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>

namespace {

struct Run {
    int code;
    std::string out, err;
};

Run run(std::vector<std::string> args) {
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main(std::move(args), gopp::os::TempDir().str(), out, err);
    return {code, out.String().str(), err.String().str()};
}

}  // namespace

TEST(CLI, HelpListsTheCommands) {
    auto r = run({"--help"});
    EXPECT_EQ(r.code, 0);
    EXPECT_NE(r.out.find("build"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("fmt"), std::string::npos) << r.out;
}

TEST(CLI, BuildHelpShowsItsFlags) {
    auto r = run({"build", "--help"});
    EXPECT_EQ(r.code, 0);
    EXPECT_NE(r.out.find("--keep-going"), std::string::npos) << r.out;
}

TEST(CLI, ENGINE003_UnknownCommandExitsWith2) {
    auto r = run({"bild"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("unknown command"), std::string::npos) << r.err;
}

TEST(CLI, ENGINE003_UnknownFlagExitsWith2) {
    auto r = run({"build", "--frobnicate"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("unknown flag"), std::string::npos) << r.err;
}

TEST(CLI, ShortFlagForKeepGoingIsAccepted) {
    // No workspace in the temp directory: the build itself fails before it starts.
    auto r = run({"build", "-k", "app"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("no jolt.workspace"), std::string::npos) << r.err;
}

// jolt generate <generator> (CLI-002). The generators of this build: compdb
// helm.lock, maven.lock and nuget.lock.
TEST(CLI002, S03_WithoutAGeneratorTheGeneratorsAreListed) {
    for (std::vector<std::string> args : {std::vector<std::string>{"generate"}, {"generate", "--help"}}) {
        auto r = run(args);
        EXPECT_EQ(r.code, 0) << args.size();
        // One per line, its name and its one-line description.
        EXPECT_NE(r.out.find("\n  compdb      Write a compilation database"), std::string::npos) << r.out;
        EXPECT_NE(r.out.find("\n  helm.lock   Pin Helm charts' dependencies"), std::string::npos) << r.out;
        EXPECT_NE(r.out.find("\n  maven.lock  Resolve java toolchains' Maven artifacts"), std::string::npos) << r.out;
        EXPECT_NE(r.out.find("\n  nuget.lock  Resolve dotnet toolchains' NuGet packages"), std::string::npos) << r.out;
        EXPECT_NE(r.out.find("jolt generate [command]"), std::string::npos) << r.out;
        EXPECT_EQ(r.err, "");
    }
    // jolt --help lists generate, not compdb.
    auto r = run({"--help"});
    EXPECT_NE(r.out.find("\n  generate "), std::string::npos) << r.out;
    EXPECT_EQ(r.out.find("\n  compdb "), std::string::npos) << r.out;
}

TEST(CLI002, S04_AGeneratorsHelpShowsItsArgumentsAndOptions) {
    auto r = run({"generate", "compdb", "--help"});
    EXPECT_EQ(r.code, 0);
    EXPECT_NE(r.out.find("jolt generate compdb [<request>...]"), std::string::npos) << r.out;
    for (const char* option : {"-o, --output", "-d, --default", "-j, --jobs", "-s, --salt"}) {
        EXPECT_NE(r.out.find(option), std::string::npos) << option << "\n" << r.out;
    }
}

TEST(CLI002, S05_AnUnknownGeneratorIsAUsageErrorWithASuggestion) {
    const std::string ws = jolt::testing::Join(jolt::testing::TempDir(), "jolt-cli002-s05-" + std::to_string(gopp::os::Getpid()));
    jolt::testing::RemoveAll(ws);
    jolt::testing::WriteFile(jolt::testing::Join(ws, "jolt.workspace"), "workspace {\n}\n");
    jolt::testing::WriteFile(jolt::testing::Join(ws, "app/jolt.build"), "task app {\n}\n");
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main({"generate", "compbd", "app"}, ws, out, err);
    const std::string e = err.String().str();
    EXPECT_EQ(code, 2);
    EXPECT_NE(e.find("unknown generator \"compbd\" for \"jolt generate\""), std::string::npos) << e;
    EXPECT_NE(e.find("Did you mean this?\n\tcompdb\n"), std::string::npos) << e;
    EXPECT_NE(e.find("The generators:\n  compdb  Write a compilation database"), std::string::npos) << e;
    EXPECT_NE(e.find("\n  helm.lock  Pin Helm charts' dependencies"), std::string::npos) << e;
    EXPECT_NE(e.find("\n  maven.lock  Resolve java toolchains' Maven artifacts"), std::string::npos) << e;
    EXPECT_NE(e.find("\n  nuget.lock  Resolve dotnet toolchains' NuGet packages"), std::string::npos) << e;
    // Nothing ran: nothing was written in the workspace.
    auto names = jolt::testing::ReadDirNames(ws);
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"app", "jolt.workspace"}));
    // A name far from every generator gets no suggestion, only the list.
    auto r = run({"generate", "solution"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("unknown generator \"solution\""), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("Did you mean"), std::string::npos) << r.err;
    EXPECT_NE(r.err.find("The generators:\n  compdb  "), std::string::npos) << r.err;
    jolt::testing::RemoveAll(ws);
}

TEST(CLI002, S06_TheReplacedCommandsNoLongerExist) {
    struct Row {
        std::vector<std::string> args;
        std::string name;
    };
    for (const Row& row : {Row{{"compdb", "app"}, "compdb"}, Row{{"helm", "lock"}, "helm"}, Row{{"maven", "lock"}, "maven"},
                          Row{{"nuget", "lock"}, "nuget"}}) {
        auto r = run(row.args);
        EXPECT_EQ(r.code, 2) << row.name;
        EXPECT_NE(r.err.find("unknown command \"" + row.name + "\" for \"jolt\""), std::string::npos) << r.err;
    }
}

TEST(CLI, CompletionScriptsAreAvailable) {
    auto r = run({"completion", "bash"});
    EXPECT_EQ(r.code, 0);
    EXPECT_NE(r.out.find("bash completion"), std::string::npos);
}

TEST(CLI, DIST007_S08_TwoModesAreAUsageErrorBeforeTheBuildStarts) {
    auto r = run({"build", "-r", "-l", "lib"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("-r and -l"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("no jolt.workspace"), std::string::npos) << "the error comes before the build starts: " << r.err;
    // One mode, given in any of its forms, starts the build, which here
    // finds no workspace.
    for (std::vector<std::string> options : {std::vector<std::string>{"-l"}, {"-ll"}, {"-r"}, {"-rr"}, {"-l", "-l"}, {"-r", "-r"}, {"--local"},
                                             {"--local-only"}, {"--remote"}, {"--remote-only"}, {"-kl"}, {"-rrk"}}) {
        std::vector<std::string> args{"build"};
        args.insert(args.end(), options.begin(), options.end());
        args.push_back("lib");
        auto ok = run(args);
        EXPECT_NE(ok.err.find("no jolt.workspace"), std::string::npos) << options[0] << ": " << ok.err;
    }
}

TEST(CLI, ENGINE008_S04_AnEmptySaltIsAnErrorBeforeTheBuildStarts) {
    auto r = run({"build", "--salt=", "lib"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("--salt"), std::string::npos) << r.err;
}

TEST(CLI, ENGINE005_S17_MinusJ0IsAUsageError) {
    auto r = run({"build", "-j", "0", "app"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("-j"), std::string::npos) << r.err;
    EXPECT_NE(r.err.find("0"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("no jolt.workspace"), std::string::npos) << "the error comes before the build starts: " << r.err;
}

TEST(CLI, ENGINE005_ANegativeOrNonNumericMinusJIsAUsageError) {
    for (auto [flag, value] : {std::pair{"-j", "-3"}, std::pair{"--jobs", "0"}, std::pair{"-j", "four"}, std::pair{"--jobs", "2.5"}}) {
        auto r = run({"build", std::string(flag) + "=" + value, "app"});
        EXPECT_EQ(r.code, 2) << flag << " " << value;
        EXPECT_NE(r.err.find("-j"), std::string::npos) << r.err;
        EXPECT_NE(r.err.find(value), std::string::npos) << r.err;
        EXPECT_EQ(r.err.find("no jolt.workspace"), std::string::npos) << r.err;
    }
}

TEST(CLI, ENGINE005_MinusJWithANumberStartsTheBuild) {
    // No workspace in the temp directory: the build itself fails before it starts.
    auto r = run({"build", "-j", "4", "app"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("no jolt.workspace"), std::string::npos) << r.err;
    EXPECT_NE(run({"build", "--help"}).out.find("-j, --jobs"), std::string::npos);
}

TEST(CLI, ENGINE005_S23_AJobserverPathThatIsntAFifoOrCharacterDeviceIsAUsageError) {
    for (const char* path : {"/etc/hosts", "/nonexistent/js"}) {
        auto r = run({"build", "--jobserver", path, "app"});
        EXPECT_EQ(r.code, 2) << path;
        EXPECT_NE(r.err.find("--jobserver"), std::string::npos) << r.err;
        EXPECT_NE(r.err.find(std::string("\"") + path + "\""), std::string::npos) << r.err;
        EXPECT_EQ(r.err.find("no jolt.workspace"), std::string::npos) << "the error comes before the build starts: " << r.err;
    }
#if !defined(_WIN32)
    // A character device is accepted: the build itself then fails before it
    // starts, for want of a workspace. (On Windows only a semaphore is, S31.)
    auto r = run({"build", "--jobserver", "/dev/null", "app"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("no jolt.workspace"), std::string::npos) << r.err;
#endif
    EXPECT_NE(run({"build", "--help"}).out.find("--jobserver"), std::string::npos);
}

TEST(CLI, ENGINE005_S31_OnWindowsAJobserverNameNoSemaphoreHasIsAUsageError) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: make's jobserver there is a named semaphore";
#else
    const std::string name = "jolt_test_nosuch_" + std::to_string(gopp::os::Getpid());
    auto r = run({"build", "--jobserver", name, "app"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("--jobserver"), std::string::npos) << r.err;
    EXPECT_NE(r.err.find("\"" + name + "\""), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("no jolt.workspace"), std::string::npos) << "the error comes before the build starts: " << r.err;
    // A semaphore of that name is accepted: the build itself then fails
    // before it starts, for want of a workspace.
    auto [h, err] = gopp::windows::CreateSemaphore(nullptr, 1, 4, name);
    ASSERT_FALSE(err) << err;
    r = run({"build", "--jobserver", name, "app"});
    gopp::windows::CloseHandle(h);
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("no jolt.workspace"), std::string::npos) << r.err;
#endif
}

TEST(CLI, ENGINE007_ForceAndItsShortFormTakeNoValue) {
    // The request after the flag isn't taken as its value: the build itself
    // starts, and fails for want of a workspace.
    for (const char* flag : {"--force", "-f"}) {
        auto r = run({"build", flag, "app"});
        EXPECT_EQ(r.code, 2) << flag;
        EXPECT_NE(r.err.find("no jolt.workspace"), std::string::npos) << flag << ": " << r.err;
    }
    auto r = run({"build", "--force=app"});
    EXPECT_EQ(r.code, 2);
    EXPECT_EQ(r.err.find("no jolt.workspace"), std::string::npos) << r.err;
}

// A request with a pattern is quoted where the shell would expand it
// (ENGINE-014 rule 8).
TEST(CLI, ENGINE014_BuildHelpSaysToQuoteAPattern) {
    auto r = run({"build", "--help"});
    EXPECT_NE(r.out.find("pattern"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("zsh"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("failglob"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("\"jolt.lib:src/dsl/*\""), std::string::npos) << r.out;
}

TEST(CLI, BuildHelpShowsForceAndSalt) {
    auto r = run({"build", "--help"});
    EXPECT_NE(r.out.find("-f, --force"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("-s, --salt"), std::string::npos) << r.out;
}

TEST(CLI, ENGINE006_S05_TheStatusLineFitsTheTerminal) {
    jolt::engine::BuildStatus s;
    s.succeeded = 12;
    s.cached = 3;
    s.running = 4;
    s.waiting = 20;
    s.failed = 1;
    s.longest = "lib:debug=false@linux-amd64-gcc cxx.compile a.o";
    s.longest_seconds = 3.2;
    std::string t = jolt::engine::StatusText(s, 200);
    EXPECT_EQ(t, "12 succeeded, 3 cached, 4 running, 20 waiting, 1 failed | lib:debug=false@linux-amd64-gcc cxx.compile a.o 3 s");
    EXPECT_EQ(jolt::engine::StatusText(s, 80).size(), 80u);
}

// Rule 14: the longest job's running time, as rule 12 writes times, but in
// whole seconds under 10 s.
TEST(CLI, ENGINE006_TheStatusLinesRunningTimeIsWrittenAsJobLinesWriteIt) {
    auto running = [](double seconds) {
        jolt::engine::BuildStatus s;
        s.longest = "a";
        s.longest_seconds = seconds;
        std::string t = jolt::engine::StatusText(s, 200);
        return t.substr(t.find(" | ") + 3);
    };
    EXPECT_EQ(running(0.0), "a 0 s");
    EXPECT_EQ(running(9.9), "a 9 s");
    EXPECT_EQ(running(59.9), "a 59 s");
    EXPECT_EQ(running(69.4), "a 1 min 9 s");
    EXPECT_EQ(running(3725.0), "a 1 h 2 min");
}

TEST(CLI, ENGINE006_S21_TheTotalTimeIsWrittenInTheLargestUnitsThatFit) {
    using jolt::engine::TotalTimeText;
    using S = std::chrono::duration<double>;
    EXPECT_EQ(TotalTimeText(S(4.25)), "4.2 s");
    EXPECT_EQ(TotalTimeText(S(42.7)), "42 s");
    EXPECT_EQ(TotalTimeText(S(80.4)), "1 min 20 s");
    EXPECT_EQ(TotalTimeText(S(3725.0)), "1 h 2 min");
}

TEST(CLI, ENGINE006_TheTotalTimeIsRoundedDown) {
    using jolt::engine::TotalTimeText;
    using S = std::chrono::duration<double>;
    EXPECT_EQ(TotalTimeText(S(0.04)), "0.0 s");
    EXPECT_EQ(TotalTimeText(S(9.99)), "9.9 s");
    EXPECT_EQ(TotalTimeText(S(10.0)), "10 s");
    EXPECT_EQ(TotalTimeText(S(59.9)), "59 s");
    EXPECT_EQ(TotalTimeText(S(60.0)), "1 min 0 s");
    EXPECT_EQ(TotalTimeText(S(3599.9)), "59 min 59 s");
    EXPECT_EQ(TotalTimeText(S(3600.0)), "1 h 0 min");
}

// ---- -d, --default (DSL-004)

TEST(CLI, DSL004_BuildInspectAndCleanTakeDAndListDoesnt) {
    for (const char* cmd : {"build", "inspect", "clean"}) {
        EXPECT_NE(run({cmd, "--help"}).out.find("-d, --default"), std::string::npos) << cmd;
    }
    auto r = run({"list", "-d", "lib:debug=true"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("unknown shorthand flag"), std::string::npos) << r.err;
}

// The error names each option as given, -d or --default (DSL-004 rule 12).
TEST(CLI, DSL004_TheErrorNamesTheOptionAsGiven) {
    std::string ws = gopp::os::TempDir().str() + "/jolt-cli-d-" + std::to_string(gopp::os::Getpid());
    gopp::os::RemoveAll(ws);
    gopp::os::MkdirAll(ws + "/lib", 0777);
    gopp::os::WriteFile(ws + "/jolt.workspace",
                        "workspace {\n  default_config = linux-amd64-gcc\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                        "  toolchain = \"gcc\"\n}\n",
                        0666);
    gopp::os::WriteFile(ws + "/lib/jolt.build", "task lib {\n  param debug: bool = false\n}\n", 0666);
    auto at = [&](std::vector<std::string> args) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        return ::Run{code, out.String().str(), err.String().str()};
    };
    for (const auto& [args, option] : std::vector<std::pair<std::vector<std::string>, std::string>>{
             {{"build", "--default", "lbi:debug=true", "lib"}, "--default lbi:debug=true"},
             {{"build", "--default=lbi:debug=true", "lib"}, "--default lbi:debug=true"},
             {{"build", "-d", "lbi:debug=true", "lib"}, "-d lbi:debug=true"},
             {{"build", "-dlbi:debug=true", "lib"}, "-d lbi:debug=true"}}) {
        auto r = at(args);
        EXPECT_EQ(r.code, 2) << option;
        EXPECT_NE(r.err.find(option + ": there is no task named \"lbi\""), std::string::npos) << r.err;
    }
    gopp::os::RemoveAll(ws);
}

TEST(CLI, ENGINE006_S47_MuteIsAnOptionOfBuild) {
    // -m and --mute take no value: the request after them isn't taken as
    // one, and the build starts and fails for want of a workspace.
    for (const char* flag : {"-m", "--mute"}) {
        auto r = run({"build", flag, "lib"});
        EXPECT_EQ(r.code, 2) << flag;
        EXPECT_NE(r.err.find("no jolt.workspace"), std::string::npos) << flag << ": " << r.err;
    }
    EXPECT_NE(run({"build", "--help"}).out.find("-m, --mute"), std::string::npos);
}

namespace {

jolt::engine::BuildStatus statusWithWindow(std::vector<std::string> window) {
    jolt::engine::BuildStatus s;
    s.window = std::move(window);
    jolt::engine::TransferStatus t;
    t.name = "x";
    s.transfers.push_back(t);
    return s;
}

}  // namespace

TEST(CLI, ENGINE006_TheWindowIsAboveTheTransferLinesAndTheStatusLine) {
    auto s = statusWithWindow({"a: 1", "a: 2"});
    auto lines = jolt::cli::RegionLines(s, 40);
    ASSERT_EQ(lines.size(), 4u);
    EXPECT_EQ(lines[0], "a: 1");
    EXPECT_EQ(lines[1], "a: 2");
    EXPECT_TRUE(lines[2].starts_with("↓ x")) << lines[2];
    EXPECT_EQ(lines[3], jolt::engine::StatusText(s, std::numeric_limits<std::size_t>::max()));
    // 2 rows: a window of one line, the last.
    lines = jolt::cli::RegionLines(s, 2);
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0], "a: 2");
    EXPECT_TRUE(lines[1].starts_with("↓ x")) << lines[1];
}

TEST(CLI, ENGINE006_TheWindowIsNoLongerThanHalfTheTerminalsRows) {
    auto s = statusWithWindow({"a: 1", "a: 2"});
    // One row: no window line.
    auto lines = jolt::cli::RegionLines(s, 1);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_TRUE(lines[0].starts_with("↓ x")) << lines[0];
}
