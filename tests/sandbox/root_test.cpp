// Tests of the Linux sandbox with an image's root file system as its root
// (SANDBOX-008 rule 2, ADR-0008): the image is /, read-only, with the job's
// mounts on top at their usual paths, and nothing else of the machine.
#include "sandbox/sandbox.hpp"

#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <string>

using namespace jolt::sandbox;
using jolt::testing::Exists;
using jolt::testing::Join;
using jolt::testing::ReadFile;
using jolt::testing::WriteFile;
namespace os = gopp::os;

namespace {

class SandboxRootTest : public ::testing::Test {
protected:
    std::string dir;

    void SetUp() override {
#if defined(__APPLE__)
        GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
#endif
        if (auto why = Unavailable()) GTEST_SKIP() << *why;
        std::string home = os::Getenv("HOME").str();
        dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                   "sandbox-root-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        jolt::testing::RemoveAll(dir);
        for (const char* d : {"ws", "out", "tmp", "home", "scratch", "image/etc", "image/usr/bin", "image/home", "image/var/tmp"}) {
            jolt::testing::MkdirAll(Join(dir, d));
        }
        WriteFile(Join(dir, "ws/in.txt"), "input\n");
        WriteFile(Join(dir, "ws/secret.txt"), "secret\n");
        // A small image: a file, a program's place, a link as unpacking
        // leaves it (relative, CACHE-004), and its own /etc/hosts.
        WriteFile(Join(dir, "image/etc/os-release"), "ID=jolt-test\n");
        WriteFile(Join(dir, "image/etc/hosts"), "10.0.0.1 image-host\n");
        WriteFile(Join(dir, "image/usr/bin/tool"), "#!/bin/false\n", 0755);
        jolt::testing::Symlink("usr/bin", Join(dir, "image/bin"));
    }
    void TearDown() override { jolt::testing::RemoveAll(dir); }

    Spec spec(std::vector<std::string> command) {
        Spec s;
        s.argv = jolt::testing::Helper(std::move(command));
        s.env = {{"PATH", "/usr/bin"}, {"HOME", Join(dir, "home")}, {"TMPDIR", Join(dir, "tmp")}};
        s.cwd = Join(dir, "out");
        s.mounts = jolt::testing::HelperMounts();
        // Not the machine's loader cache, which the static test program
        // doesn't need: an image has its own.
        std::erase_if(s.mounts, [](const Mount& m) { return m.path == "/etc/ld.so.cache"; });
        s.mounts.push_back(Mount{Join(dir, "ws/in.txt"), false});
        s.mounts.push_back(Mount{Join(dir, "out"), true});
        s.tmp = Join(dir, "tmp");
        s.home = Join(dir, "home");
        s.scratch = Join(dir, "scratch");
        s.root = Join(dir, "image");
        return s;
    }

    Result run(std::vector<std::string> command) {
        Result r = jolt::sandbox::Run(spec(std::move(command)));
        if (r.error) ADD_FAILURE() << *r.error;
        return r;
    }
};

}  // namespace

TEST_F(SandboxRootTest, SANDBOX008_TheImagesFilesAreTheRoot) {
    auto r = run({"read", "/etc/os-release"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "ID=jolt-test\n");
    // Its links stay links, read through as in the image.
    r = run({"link", "/bin"});
    EXPECT_NE(r.output.find("link"), std::string::npos) << r.output;
    r = run({"exists", "/bin/tool"});
    EXPECT_EQ(r.output, "visible\n");
}

TEST_F(SandboxRootTest, SANDBOX008_TheJobsMountsAreAtTheirUsualPaths) {
    auto r = run({"copy", Join(dir, "ws/in.txt"), Join(dir, "out/out.txt")});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "out/out.txt")), "input\n");
    // The temp directory is /tmp, the job's own.
    r = run({"write", "/tmp/t.txt", "x"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "tmp/t.txt")), "x\n");
}

TEST_F(SandboxRootTest, SANDBOX008_NothingElseOfTheMachineIsVisible) {
    auto r = run({"exists", Join(dir, "ws/secret.txt")});
    EXPECT_EQ(r.output, "missing\n");
    // Nor the machine's system files, which the image doesn't have.
    r = run({"exists", "/etc/ld.so.cache"});
    EXPECT_EQ(r.output, "missing\n");
    r = run({"exists", "/etc/passwd"});
    EXPECT_EQ(r.output, "missing\n");
}

TEST_F(SandboxRootTest, SANDBOX008_TheRootIsReadOnly) {
    auto r = run({"write", "/etc/os-release", "changed"});
    EXPECT_NE(r.exit_code, 0) << r.output;
    r = run({"write", "/new.txt", "x"});
    EXPECT_NE(r.exit_code, 0) << r.output;
    r = run({"write", "/usr/bin/new", "x"});
    EXPECT_NE(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "image/etc/os-release")), "ID=jolt-test\n");
    EXPECT_FALSE(Exists(Join(dir, "image/new.txt")));
    EXPECT_FALSE(Exists(Join(dir, "image/usr/bin/new")));
}

// /etc/hosts holds only localhost, as SANDBOX-002 says, over the image's;
// the image's directory is left as it was.
TEST_F(SandboxRootTest, SANDBOX008_SystemFilesOfTheSandboxGoOverTheImages) {
    auto r = run({"read", "/etc/hosts"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output.find("image-host"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("localhost"), std::string::npos) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "image/etc/hosts")), "10.0.0.1 image-host\n");
    // Mount points made for the job's paths are made in the sandbox, not in
    // the image's directory.
    EXPECT_EQ(jolt::testing::ReadDirNames(Join(dir, "image/home")).size(), 0u);
}

// argv[0] without a directory is found on PATH inside the image.
TEST_F(SandboxRootTest, SANDBOX008_ProgramsAreFoundOnPathInsideTheImage) {
    Spec s = spec({"exists", "/"});
    s.argv = {"tool"};
    Result r = jolt::sandbox::Run(s);
    // Found, and run: a script whose interpreter the image lacks can't
    // start, which is a failure of the command, not "not found".
    EXPECT_FALSE(r.error && r.error->find("not found on the job's PATH") != std::string::npos) << *r.error;
    s.argv = {"missing-tool"};
    r = jolt::sandbox::Run(s);
    ASSERT_TRUE(r.error);
    EXPECT_NE(r.error->find("not found on the job's PATH"), std::string::npos) << *r.error;
}

// SANDBOX-008 rule 2 and S10: a job in an image sees the image's own
// /etc/passwd and /etc/group, as the image has them, not files that list
// only the user and group jolt (SANDBOX-002).
TEST_F(SandboxRootTest, SANDBOX008_S10_AJobInAnImageSeesTheImagesUsersAndGroups) {
    WriteFile(Join(dir, "image/etc/passwd"), "root:x:0:0:root:/root:/bin/sh\napp:x:1000:1000:app:/home/app:/bin/sh\n");
    WriteFile(Join(dir, "image/etc/group"), "root:x:0:\napp:x:1000:\n");
    auto r = run({"read", "/etc/passwd"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "root:x:0:0:root:/root:/bin/sh\napp:x:1000:1000:app:/home/app:/bin/sh\n");
    r = run({"read", "/etc/group"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "root:x:0:\napp:x:1000:\n");
    // Read-only, as the rest of the image.
    r = run({"write", "/etc/passwd", "jolt:x:1000:1000::/home:/bin/sh"});
    EXPECT_NE(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "image/etc/passwd")), "root:x:0:0:root:/root:/bin/sh\napp:x:1000:1000:app:/home/app:/bin/sh\n");
}
