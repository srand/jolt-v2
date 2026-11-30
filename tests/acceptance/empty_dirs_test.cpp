// End-to-end tests of empty directories in artifacts (CACHE-005): a job's
// empty output directories are kept, placed empty in .jolt/out and in a
// dependent job's sandbox, may be named by a link, and count in a
// dependent's fingerprint. The jobs write and list their trees with the
// test program (host jolttest, "__jolt-test tree" and "lsdirs").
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

// The Background's "rootfs": a job that writes the file bin/busybox and
// the empty directories tmp and usr/lib below ${out}; "image", whose job
// lists the directories of the rootfs it requires.
const char* rules = R"(host jolttest

rule rootfs {
  param outs: list<string> = ["bin/", "tmp/", "usr/"]
  param entries: list<string> = ["bin/busybox=busybox", "tmp/", "usr/lib/"]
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
    run     = ["${host.jolttest}", "__jolt-test", "lsdirs", "${out}/seen.txt"] + deps.fs.files
  }
  export out { files = outputs(".txt") }
}
)";

class EmptyDirsTest : public ::testing::Test {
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
                        ("emptydirs-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
    static bool emptyDir(const fs::path& p) {
        std::error_code ec;
        return fs::is_directory(fs::symlink_status(p, ec)) && fs::is_empty(p, ec);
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

TEST_F(EmptyDirsTest, CACHE005_S01_AJobsEmptyOutputDirectoriesAreKept) {
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(emptyDir(out("rootfs", "fs") / "tmp"));
    EXPECT_TRUE(emptyDir(out("rootfs", "fs") / "usr/lib"));
    EXPECT_EQ(read(out("rootfs", "fs") / "bin/busybox"), "busybox");
    // In the local cache, by their paths alone.
    std::string fp = fingerprintOf(r, "rootfs@linux-amd64-gcc");
    ASSERT_FALSE(fp.empty());
    EXPECT_TRUE(emptyDir(stored(fp) / "tmp"));
    std::string manifest = read(stored(fp).parent_path() / "manifest");
    EXPECT_NE(manifest.find("d tmp\n"), std::string::npos) << manifest;
    EXPECT_NE(manifest.find("d usr/lib\n"), std::string::npos) << manifest;
    EXPECT_EQ(manifest.find("d usr\n"), std::string::npos) << "usr isn't empty:\n" << manifest;
}

TEST_F(EmptyDirsTest, CACHE005_S01_AFullyCachedBuildPlacesTheEmptyDirectoriesAgain) {
    ASSERT_EQ(run({"rootfs"}).exit_code, 0) << printed;
    fs::remove_all(ws / ".jolt/out");
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed, "");
    EXPECT_TRUE(emptyDir(out("rootfs", "fs") / "tmp"));
    EXPECT_TRUE(emptyDir(out("rootfs", "fs") / "usr/lib"));
}

TEST_F(EmptyDirsTest, CACHE005_S01_OnlyDeclaredOutputsKeepTheirEmptyDirectories) {
    // An empty directory outside the declared outputs is left out, as files
    // are (SANDBOX-001).
    rootfs("    outs    = [\"bin/\", \"usr/\"]\n"
           "    entries = [\"bin/busybox=busybox\", \"tmp/\", \"usr/lib/\"]\n");
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(emptyDir(out("rootfs", "fs") / "usr/lib"));
    EXPECT_FALSE(fs::exists(out("rootfs", "fs") / "tmp"));
}

TEST_F(EmptyDirsTest, CACHE005_S03_ALinkMayNameAnEmptyDirectory) {
    rootfs("    outs    = [\"bin/\", \"tmp/\", \"usr/\", \"lib\"]\n"
           "    entries = [\"bin/busybox=busybox\", \"tmp/\", \"usr/lib/\", \"lib->usr/lib\"]\n");
    auto r = run({"rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    fs::path lib = out("rootfs", "fs") / "lib";
    ASSERT_TRUE(fs::is_symlink(lib)) << lib;
    EXPECT_EQ(fs::read_symlink(lib), fs::path("usr/lib"));
    EXPECT_TRUE(emptyDir(out("rootfs", "fs") / "usr/lib"));
    EXPECT_TRUE(fs::is_directory(lib));
}

TEST_F(EmptyDirsTest, CACHE005_S04_ADependentJobSeesTheEmptyDirectoriesAndTheyCountInItsFingerprint) {
    auto r1 = run({"image"});
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << printed;
    // Staged in its sandbox: tmp and usr/lib, empty.
    EXPECT_EQ(read(out("image", "out") / "seen.txt"), "bin/\nbin/busybox\ntmp/ (empty)\nusr/\nusr/lib/ (empty)\n");
    std::string before = fingerprintOf(r1, "image@linux-amd64-gcc");

    // rootfs no longer writes tmp.
    rootfs("    outs    = [\"bin/\", \"usr/\"]\n"
           "    entries = [\"bin/busybox=busybox\", \"usr/lib/\"]\n");
    auto r2 = run({"image"});
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << printed;
    EXPECT_NE(printed.find("succeeded image@linux-amd64-gcc"), std::string::npos) << "the job of image runs again:\n" << printed;
    EXPECT_EQ(read(out("image", "out") / "seen.txt"), "bin/\nbin/busybox\nusr/\nusr/lib/ (empty)\n");
    EXPECT_NE(fingerprintOf(r2, "image@linux-amd64-gcc"), before);

    // Nor usr/lib: usr/ is then empty itself, and kept.
    rootfs("    outs    = [\"bin/\", \"usr/\"]\n"
           "    entries = [\"bin/busybox=busybox\", \"usr/\"]\n");
    auto r3 = run({"image"});
    ASSERT_EQ(r3.exit_code, 0) << errors(r3) << printed;
    EXPECT_NE(printed.find("succeeded image@linux-amd64-gcc"), std::string::npos) << printed;
    EXPECT_EQ(read(out("image", "out") / "seen.txt"), "bin/\nbin/busybox\nusr/ (empty)\n");
}
