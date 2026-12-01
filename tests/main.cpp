// The test program's main: also the sandbox's PID 1 when the sandbox tests
// start it again (ADR-0008), the command the tests run in sandboxes, and
// Jolt's pkg-config in the jobs they run (PKGCONFIG-001).
#include "golang/primitives.hpp"
#include "pkgconfig/pkgconfig.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include <unistd.h>

int main(int argc, char** argv) {
    if (auto code = jolt::pkgconfig::ProgramMain(argc, argv)) return *code;
    // Started as jolt-go, Jolt's Go helper, in a Go job's sandbox (GO-001).
    if (auto code = jolt::golang::ProgramMain(argc, argv)) return *code;
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    // The tests' own command, which their sandboxes and jobs run.
    if (auto code = jolt::testing::HelperMain(argc, argv)) return *code;
    // The user's own files in $XDG_CONFIG_HOME/jolt, such as client.conf
    // (DSL-026), machine.conf and the token file, are never read: the
    // tests' is a directory that doesn't exist. Tests give their own.
    std::string xdg = (std::filesystem::temp_directory_path() / ("jolt-tests-no-config-" + std::to_string(::getpid()))).string();
    ::setenv("XDG_CONFIG_HOME", xdg.c_str(), 1);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
