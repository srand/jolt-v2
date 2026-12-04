// End-to-end tests of symbolic links in artifacts (CACHE-004): a job's
// output links are stored as links, never followed, placed as links in
// .jolt/out and in a dependent job's sandbox, and checked against the
// target rule. The jobs write their trees with the test program (host
// jolttest, "__jolt-test tree").
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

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
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        jolt::testing::HelperOnPath();  // host jolttest
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "links-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        if (!ws.empty()) RemoveAll(Dir(ws));
    }

    // The task rootfs, with these lines in its use block.
    void rootfs(const std::string& use) {
        write("rootfs/jolt.build", "task rootfs {\n  use rule.rootfs" + (use.empty() ? std::string() : " {\n" + use + "  }") + "\n}\n");
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    static std::string read(const std::string& p) {
        return ReadFile(p);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        // Only jobs print: the client's slower work isn't named however
        // loaded the machine is (ENGINE-006).
        o.activity_after = std::chrono::hours(1);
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
    std::string out(const std::string& task, const std::string& artifact) const { return Join(ws, ".jolt/out/linux-amd64-gcc", task, artifact); }

    // The local cache's stored copy of the artifact of fingerprint fp.
    std::string stored(const std::string& fp) const { return Join(cache, "artifacts", fp.substr(0, 2), fp, "files"); }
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
    std::string sh = Join(out("rootfs", "fs"), "bin/sh");
    ASSERT_TRUE(IsSymlink(sh)) << sh;
    EXPECT_EQ(Readlink(sh), std::string("busybox"));
    EXPECT_EQ(read(sh), "busybox");
    // One copy of busybox's content, in the local cache too: the link holds
    // none.
    std::string fp = fingerprintOf(r, "rootfs@linux-amd64-gcc");
    ASSERT_FALSE(fp.empty());
    EXPECT_TRUE(LstatIsRegular(Join(stored(fp), "bin/busybox")));
    EXPECT_TRUE(IsSymlink(Join(stored(fp), "bin/sh")));
    EXPECT_EQ(Readlink(Join(stored(fp), "bin/sh")), std::string("busybox"));
    std::string manifest = read(Join(Dir(stored(fp)), "manifest"));
    EXPECT_NE(manifest.find("l 7 busybox bin/sh\n"), std::string::npos) << manifest;
}

TEST_F(LinksTest, CACHE004_S01_AFullyCachedBuildPlacesTheLinkAgain) {
    ASSERT_EQ(run({"rootfs"}).exit_code, 0) << printed;
    RemoveAll(Join(ws, ".jolt/out"));
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed, "");
    EXPECT_EQ(Readlink(Join(out("rootfs", "fs"), "bin/sh")), std::string("busybox"));
}

TEST_F(LinksTest, CACHE004_S03_ADependentJobSeesTheLinkAndItsTargetCountsInItsFingerprint) {
    auto r1 = run({"image"});
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << printed;
    EXPECT_EQ(read(Join(out("image", "out"), "seen.txt")), "link -> busybox: busybox\n");
    std::string before = fingerprintOf(r1, "image@linux-amd64-gcc");

    rootfs("    entries = [\"bin/busybox=busybox\", \"bin/busybox.static=static\", \"bin/sh->busybox.static\"]\n");
    auto r2 = run({"image"});
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << printed;
    EXPECT_NE(printed.find("succeeded image@linux-amd64-gcc"), std::string::npos) << "the job of image runs again:\n" << printed;
    EXPECT_EQ(read(Join(out("image", "out"), "seen.txt")), "link -> busybox.static: static\n");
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
    EXPECT_FALSE(Exists(out("rootfs", "fs"))) << "a failed job publishes nothing";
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
    std::string lib = Join(out("rootfs", "fs"), "lib");
    ASSERT_TRUE(IsSymlink(lib)) << lib;
    EXPECT_EQ(Readlink(lib), std::string("usr/lib"));
    EXPECT_EQ(read(Join(lib, "libc.so")), "libc");
}

namespace {

// A named artifact that names a link of its job's artifact: wherever the
// link is placed by name, what it names is placed too (CACHE-004 rule 9).
// "protoc" writes a program and its versioned name as CMake installs it,
// and its bin artifact names only the link, as rule.cmake's does
// (CMAKE-001 rule 9); "lib" writes a shared library with its two versioned
// links, and its artifact so names only the first link of the chain.
const char* namedLinkRules = R"(rule protoc {
  use host.jolttest
  job {
    outputs = ["install/bin/protoc-3.21.12.0", "install/bin/protoc"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "install/bin/protoc-3.21.12.0=protoc", "install/bin/protoc->protoc-3.21.12.0"]
  }
  export bin { program = outputs("/protoc") }
}

rule gen {
  tool protoc = task protoc
  use host.jolttest
  job {
    outputs = ["seen.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "readlink", "${out}/seen.txt", "${protoc}"]
  }
  export out { files = outputs(".txt") }
}

rule lib {
  use host.jolttest
  job {
    outputs = ["lib/libfoo.so.1.2.3", "lib/libfoo.so.1", "lib/libfoo.so"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "lib/libfoo.so.1.2.3=foo", "lib/libfoo.so.1->libfoo.so.1.2.3", "lib/libfoo.so->libfoo.so.1"]
  }
  export so { files = outputs("/libfoo.so") }
}

rule app {
  use host.jolttest
  job {
    inputs  = deps.so.files
    outputs = ["seen.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "readlink", "${out}/seen.txt"] + deps.so.files
  }
  export out { files = outputs(".txt") }
}
)";

}  // namespace

TEST_F(LinksTest, CACHE004_S13_AToolWhoseProgramIsALinkGetsWhatTheLinkNames) {
    write("build/rules/named.rules", namedLinkRules);
    write("protoc/jolt.build", "task protoc {\n  use rule.protoc\n}\n");
    write("gen/jolt.build", "task gen {\n  use rule.gen\n}\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The job read the program through its link.
    EXPECT_EQ(read(Join(out("gen", "out"), "seen.txt")), "link -> protoc-3.21.12.0: protoc\n");
    // And in .jolt/out, the bin artifact holds the link and what it names.
    auto p = run({"protoc"});
    ASSERT_EQ(p.exit_code, 0) << errors(p) << printed;
    EXPECT_EQ(Readlink(Join(out("protoc", "bin"), "install/bin/protoc")), std::string("protoc-3.21.12.0"));
    EXPECT_TRUE(LstatIsRegular(Join(out("protoc", "bin"), "install/bin/protoc-3.21.12.0")));
}

TEST_F(LinksTest, CACHE004_S14_ADependencysLinkAndTheLinksItLeadsThroughArePlacedWithWhatTheyName) {
    write("build/rules/named.rules", namedLinkRules);
    write("lib/jolt.build", "task lib {\n  use rule.lib\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.app\n}\n");
    auto r = run({"app", "lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(Join(out("app", "out"), "seen.txt")), "link -> libfoo.so.1: foo\n");
    const std::string so = Join(out("lib", "so"), "lib");
    EXPECT_EQ(Readlink(Join(so, "libfoo.so")), std::string("libfoo.so.1"));
    EXPECT_EQ(Readlink(Join(so, "libfoo.so.1")), std::string("libfoo.so.1.2.3"));
    EXPECT_TRUE(LstatIsRegular(Join(so, "libfoo.so.1.2.3")));
    EXPECT_EQ(read(Join(so, "libfoo.so")), "foo");
}
