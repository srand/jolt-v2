// The test program's main: also the sandbox's PID 1 when the sandbox tests
// start it again (ADR-0008).
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

int main(int argc, char** argv) {
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
