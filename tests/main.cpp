// The test program's main: also the sandbox's PID 1 when the sandbox tests
// start it again (ADR-0008), and the command the tests run in sandboxes.
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

int main(int argc, char** argv) {
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    // The tests' own command, which their sandboxes and jobs run.
    if (auto code = jolt::testing::HelperMain(argc, argv)) return *code;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
