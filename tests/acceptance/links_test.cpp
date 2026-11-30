// End-to-end tests of symbolic links in artifacts (CACHE-004): a job's
// output links are stored as links, never followed, placed as links in
// .jolt/out and in a dependent job's sandbox, and checked against the
// target rule. The jobs write their trees with the test program (host
// jolttest, "__jolt-test tree").
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

// The Background's "rootfs": a job that writes the entries it is given
// ("path=text", "path->target") below ${out}, and "image", whose job reads
// "bin/sh" of the rootfs it requires.
const char* rules = R"(host jolttest

rule rootfs {
  param outs: list<string> = ["bin/"]
  param entries: list<string> = ["bin/busybox=busybox", "bin/sh->busybox"]
  use host.jolttest
  job {
    outputs = outs
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}"] + entries
  }
  export fs { files = outputs("") }
}

rule image {
  use host.jolttest
  job {
    inputs  = deps.fs.files
    outputs = ["seen.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "readlink", "${out}/seen.txt"] + deps.fs.files + ["sh"]
  }
  export out { files = outputs(".txt") }
}
)";

class LinksTest : public ::testing::Test {
protected:
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        jolt::testing::HelperOnPath();  // host jolttest
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("links-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("build/rules/test.rules", rules);
        rootfs("");
        write("image/jolt.build", "task image {\n  requires = [rootfs]\n  use rule.image\n}\n");
    }
    void TearDown() override {
        std::error_code ec;
        if (!ws.empty()) fs::remove_all(ws.parent_path(), ec);
    }

    // The task rootfs, with these lines in its use block.
    void rootfs(const std::string& use) {
        write("rootfs/jolt.build", "task rootfs {\n  use rule.rootfs" + (use.empty() ? std::string() : " {\n" + use + "  }") + "\n}\n");
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    fs::path out(const std::string& task, const std::string& artifact) const { return ws / ".jolt/out/linux-amd64-gcc" / task / artifact; }

    // The local cache's stored copy of the artifact of fingerprint fp.
    fs::path stored(const std::string& fp) const { return cache / "artifacts" / fp.substr(0, 2) / fp / "files"; }
    static std::string fingerprintOf(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& f : i.fingerprints) {
                if (!f.empty()) return f;
            }
        }
        return "";
    }
};

}  // namespace

TEST_F(LinksTest, CACHE004_S01_AJobsOutputLinkIsKeptAsALink) {
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    fs::path sh = out("rootfs", "fs") / "bin/sh";
    ASSERT_TRUE(fs::is_symlink(sh)) << sh;
    EXPECT_EQ(fs::read_symlink(sh), fs::path("busybox"));
    EXPECT_EQ(read(sh), "busybox");
    // One copy of busybox's content, in the local cache too: the link holds
    // none.
    std::string fp = fingerprintOf(r, "rootfs@linux-amd64-gcc");
    ASSERT_FALSE(fp.empty());
    EXPECT_TRUE(fs::is_regular_file(fs::symlink_status(stored(fp) / "bin/busybox")));
    EXPECT_TRUE(fs::is_symlink(stored(fp) / "bin/sh"));
    EXPECT_EQ(fs::read_symlink(stored(fp) / "bin/sh"), fs::path("busybox"));
    std::string manifest = read(stored(fp).parent_path() / "manifest");
    EXPECT_NE(manifest.find("l 7 busybox bin/sh\n"), std::string::npos) << manifest;
}

TEST_F(LinksTest, CACHE004_S01_AFullyCachedBuildPlacesTheLinkAgain) {
    ASSERT_EQ(run({"rootfs"}).exit_code, 0) << printed;
    fs::remove_all(ws / ".jolt/out");
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed, "");
    EXPECT_EQ(fs::read_symlink(out("rootfs", "fs") / "bin/sh"), fs::path("busybox"));
}

TEST_F(LinksTest, CACHE004_S03_ADependentJobSeesTheLinkAndItsTargetCountsInItsFingerprint) {
    auto r1 = run({"image"});
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << printed;
    EXPECT_EQ(read(out("image", "out") / "seen.txt"), "link -> busybox: busybox\n");
    std::string before = fingerprintOf(r1, "image@linux-amd64-gcc");

    rootfs("    entries = [\"bin/busybox=busybox\", \"bin/busybox.static=static\", \"bin/sh->busybox.static\"]\n");
    auto r2 = run({"image"});
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << printed;
    EXPECT_NE(printed.find("succeeded image@linux-amd64-gcc"), std::string::npos) << "the job of image runs again:\n" << printed;
    EXPECT_EQ(read(out("image", "out") / "seen.txt"), "link -> busybox.static: static\n");
    EXPECT_NE(fingerprintOf(r2, "image@linux-amd64-gcc"), before);
}

TEST_F(LinksTest, CACHE004_S04_ALinkWithAnAbsoluteTargetFailsTheJob) {
    rootfs("    entries = [\"bin/busybox=busybox\", \"bin/sh->/bin/busybox\"]\n");
    auto r = run({"rootfs"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("rootfs@linux-amd64-gcc"), std::string::npos) << e;
    EXPECT_NE(e.find("\"bin/sh\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"/bin/busybox\""), std::string::npos) << e;
    EXPECT_FALSE(fs::exists(out("rootfs", "fs"))) << "a failed job publishes nothing";
}

TEST_F(LinksTest, CACHE004_S05_ALinkThatLeadsOutsideTheArtifactFailsTheJob) {
    rootfs("    entries = [\"bin/busybox=busybox\", \"bin/sh->../../busybox\"]\n");
    auto r = run({"rootfs"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("rootfs@linux-amd64-gcc"), std::string::npos) << e;
    EXPECT_NE(e.find("\"bin/sh\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"../../busybox\""), std::string::npos) << e;
    EXPECT_NE(e.find("outside the artifact"), std::string::npos) << e;
}

TEST_F(LinksTest, CACHE004_S06_ADanglingLinkFailsTheJob) {
    rootfs("    entries = [\"bin/busybox=busybox\", \"bin/sh->ash\"]\n");
    auto r = run({"rootfs"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("rootfs@linux-amd64-gcc"), std::string::npos) << e;
    EXPECT_NE(e.find("\"bin/sh\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"ash\""), std::string::npos) << e;
    EXPECT_NE(e.find("names nothing"), std::string::npos) << e;
}

TEST_F(LinksTest, CACHE004_S06_ACycleOfLinksFailsTheJob) {
    rootfs("    entries = [\"bin/busybox=busybox\", \"bin/sh->ash\", \"bin/ash->sh\"]\n");
    auto r = run({"rootfs"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("names nothing"), std::string::npos) << errors(r);
}

TEST_F(LinksTest, CACHE004_S07_ALinkToADirectoryIsAllowed) {
    rootfs("    outs    = [\"bin/\", \"usr/\", \"lib\"]\n"
           "    entries = [\"bin/busybox=busybox\", \"bin/sh->busybox\", \"usr/lib/libc.so=libc\", \"lib->usr/lib\"]\n");
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    fs::path lib = out("rootfs", "fs") / "lib";
    ASSERT_TRUE(fs::is_symlink(lib)) << lib;
    EXPECT_EQ(fs::read_symlink(lib), fs::path("usr/lib"));
    EXPECT_EQ(read(lib / "libc.so"), "libc");
}
