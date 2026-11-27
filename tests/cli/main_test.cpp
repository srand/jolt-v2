// Tests of the jolt command line (ADR-0011).
#include "cli/main.hpp"
#include "engine/session.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <filesystem>

namespace {

struct Run {
    int code;
    std::string out, err;
};

Run run(std::vector<std::string> args) {
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main(std::move(args), std::filesystem::temp_directory_path(), out, err);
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

TEST(CLI, CompletionScriptsAreAvailable) {
    auto r = run({"completion", "bash"});
    EXPECT_EQ(r.code, 0);
    EXPECT_NE(r.out.find("bash completion"), std::string::npos);
}

TEST(CLI, ENGINE008_S04_AnEmptySaltIsAnErrorBeforeTheBuildStarts) {
    auto r = run({"build", "--salt=", "lib"});
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("--salt"), std::string::npos) << r.err;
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
