// The fixed paths of a job, put at their real ones off Linux (SANDBOX-001 rule 18).
#include "engine/job_paths.hpp"

#include <gtest/gtest.h>

namespace {

using jolt::engine::AtRealPaths;
using jolt::engine::PlacedPath;

const std::vector<PlacedPath> placed = {{"/jolt/src", "C:/git/jolt/src"}, {"/jolt/deps", "C:/c/jobs/1/deps"}, {"/jolt/src/gen.h", "C:/c/gen.h"},
                                        {"/jolt/go/bin/jolt-go", "C:/c/helpers/jolt-go.exe"}};

TEST(JobPathsTest, SANDBOX001_FixedPathsBecomeRealOnes) {
    EXPECT_EQ(AtRealPaths("/jolt/src", placed), "C:/git/jolt/src");
    EXPECT_EQ(AtRealPaths("/jolt/src/a/b.c", placed), "C:/git/jolt/src/a/b.c");
    EXPECT_EQ(AtRealPaths("/jolt/go/bin/jolt-go", placed), "C:/c/helpers/jolt-go.exe");
    EXPECT_EQ(AtRealPaths("-I/jolt/src -L/jolt/deps/l", placed), "-IC:/git/jolt/src -LC:/c/jobs/1/deps/l");
    EXPECT_EQ(AtRealPaths("--path=/jolt/deps;/jolt/src\n", placed), "--path=C:/c/jobs/1/deps;C:/git/jolt/src\n");
}

TEST(JobPathsTest, SANDBOX001_TheLongestFixedPathCounts) {
    EXPECT_EQ(AtRealPaths("/jolt/src/gen.h", placed), "C:/c/gen.h");
    EXPECT_EQ(AtRealPaths("/jolt/src/gen.hpp", placed), "C:/git/jolt/src/gen.hpp");
}

TEST(JobPathsTest, SANDBOX001_RealPathsAndOtherNamesStay) {
    for (const char* s : {"C:/git/jolt/src/a.c", "-IC:/git/jolt/src", "C:/jolt/src", "/jolt/srcs", "/jolt/src-2", "x/jolt/src", "/jolt/coverage/k/a", ""}) {
        EXPECT_EQ(AtRealPaths(s, placed), s);
    }
}

}  // namespace
