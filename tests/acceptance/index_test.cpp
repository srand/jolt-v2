// End-to-end tests of the workspace index (DIST-001 rules 3 to 5, ADR-0019)
// and of the CPUs its hashing threads take (ENGINE-005 rule 14): which files
// a build hashes, where the index is kept, and a workspace file that
// changes during the build.
#include "engine/cpus.hpp"
#include "engine/session.hpp"
#include "ident/index.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>

#include <sys/stat.h>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

const char* rules = R"(host sh

rule text.shout {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "while read l; do echo \"$l!\"; done < \"$0\" > ${out}/out.txt", src]
  }
  export out { files = outputs(".txt") }
}
)";

class WorkspaceIndexTest : public ::testing::Test {
protected:
    fs::path base, ws, cache, slots;
    std::string printed;
    std::mutex printedMu;
    std::function<void(const std::string&)> onPrint;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("index-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "a";
        cache = base / "cache";
        slots = base / "cpu-slots";
        makeWorkspace(ws);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(base, ec);
    }

    // A file last modified an hour ago, so that the index trusts its time
    // (DIST-001's 2 s rule).
    static void write(const fs::path& root, const std::string& rel, const std::string& text) {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel, std::ios::binary) << text;
        fs::last_write_time(root / rel, fs::file_time_type::clock::now() - std::chrono::hours(1));
    }
    static void makeWorkspace(const fs::path& root) {
        write(root, "jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write(root, "build/rules/test.rules", rules);
        write(root, "src/jolt.build", "task lib {\n  use rule.text.shout { src = \"a.cpp\" }\n}\n");
        write(root, "src/a.cpp", "int a;\n");
        write(root, "src/x.cpp", "int x;\n");
        write(root, "src/old.cpp", "int old;\n");
    }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

    SessionResult run(const fs::path& root, std::vector<std::string> requests, std::optional<int> jobs = std::nullopt) {
        {
            std::lock_guard lock(printedMu);
            printed.clear();
        }
        SessionOptions o;
        o.cwd = root;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = 2;  // the debug level: the files hashed (ENGINE-006)
        o.cpus = 16;
        o.cpu_slots_dir = slots;
        o.jobs = jobs;
        o.print = [this](const std::string& s) {
            {
                std::lock_guard lock(printedMu);
                printed += s;
            }
            if (onPrint) onPrint(s);
        };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The files the last build hashed: workspace paths, and absolute paths
    // of files outside the workspace.
    std::set<std::string> hashed() {
        std::lock_guard lock(printedMu);
        std::set<std::string> out;
        std::istringstream in(printed);
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with("index: hashed ")) out.insert(line.substr(14));
        }
        return out;
    }
    static std::set<std::string> inWorkspace(const std::set<std::string>& files) {
        std::set<std::string> out;
        for (const auto& f : files) {
            if (!f.starts_with("/")) out.insert(f);
        }
        return out;
    }
    // The summary line's files hashed and threads (ENGINE-006's debug level).
    struct Summary {
        std::size_t hashed = 0;
        int threads = 0;
    };
    std::optional<Summary> summary() {
        std::lock_guard lock(printedMu);
        std::smatch m;
        static const std::regex re(R"(index: \d+ entries, (\d+) hashed on at most (\d+) threads)");
        if (!std::regex_search(printed, m, re)) return std::nullopt;
        return Summary{std::stoul(m[1].str()), std::stoi(m[2].str())};
    }
    std::vector<std::string> indexed(const fs::path& root) {
        auto c = jolt::ident::ReadIndexFile(jolt::ident::IndexFileOf(cache, root));
        std::vector<std::string> out;
        if (c) {
            for (const auto& e : c->workspace) out.push_back(e.path);
        }
        return out;
    }
    std::size_t artifactsStored() {
        std::size_t n = 0;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(cache / "artifacts", ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it.depth() == 1 && it->is_directory()) ++n;
        }
        return n;
    }
    // n files of data/, each changed if again.
    void manyFiles(int n, bool again) {
        for (int k = 0; k < n; ++k) write(ws, std::format("data/d{}/f{}.txt", k / 100, k), std::format("{} {}\n", k, again ? "changed" : ""));
    }
};

}  // namespace

TEST_F(WorkspaceIndexTest, DIST001_S22_EachCheckoutKeepsItsOwnIndexOfHashes) {
    // Two worktrees of one repository: the same files in two directories,
    // with one local cache.
    fs::path b = base / "b";
    makeWorkspace(b);
    ASSERT_EQ(run(ws, {"lib"}).exit_code, 0) << printed;
    ASSERT_EQ(run(b, {"lib"}).exit_code, 0) << printed;
    fs::path indexA = jolt::ident::IndexFileOf(cache, ws), indexB = jolt::ident::IndexFileOf(cache, b);
    EXPECT_NE(indexA, indexB);
    ASSERT_TRUE(fs::exists(indexA));
    ASSERT_TRUE(fs::exists(indexB));
    EXPECT_FALSE(fs::exists(ws / ".jolt" / "index"));  // the workspace holds no index

    write(b, "src/x.cpp", "int x = 2;\n");
    std::string bytesB = read(indexB);
    auto timeB = fs::last_write_time(indexB);

    auto r = run(ws, {"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(inWorkspace(hashed()), std::set<std::string>{});  // nothing of a changed
    EXPECT_EQ(read(indexB), bytesB);
    EXPECT_EQ(fs::last_write_time(indexB), timeB);
}

TEST_F(WorkspaceIndexTest, DIST001_S23_ADeletedFileLeavesTheIndex) {
    ASSERT_EQ(run(ws, {"lib"}).exit_code, 0) << printed;
    auto before = indexed(ws);
    EXPECT_NE(std::find(before.begin(), before.end(), "src/old.cpp"), before.end());
    fs::remove(ws / "src/old.cpp");
    auto r = run(ws, {"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto after = indexed(ws);
    EXPECT_EQ(std::find(after.begin(), after.end(), "src/old.cpp"), after.end());
    EXPECT_NE(std::find(after.begin(), after.end(), "src/a.cpp"), after.end());
}

TEST_F(WorkspaceIndexTest, DIST001_S24_AWorkspaceFileChangedDuringTheBuildFailsTheJobThatReadsIt) {
    // Changed once the build has indexed the workspace, before the job
    // that reads it is staged.
    bool changed = false;
    onPrint = [&](const std::string& s) {
        if (!changed && s.starts_with("index: ") && s.find(" entries, ") != std::string::npos) {
            std::ofstream(ws / "src/a.cpp", std::ios::binary) << "int a = 42;\n";
            changed = true;
        }
    };
    auto r = run(ws, {"lib"});
    ASSERT_TRUE(changed) << printed;
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("src/a.cpp changed during the build"), std::string::npos) << e;
    EXPECT_EQ(artifactsStored(), 0u);
    // A later build indexes the new content.
    onPrint = {};
    auto again = run(ws, {"lib"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/lib/out/out.txt"), "int a = 42;!\n");
}

TEST_F(WorkspaceIndexTest, DIST001_S25_ToolchainFilesAreHashedAgainOnlyWhenTheyChange) {
    ASSERT_EQ(run(ws, {"lib"}).exit_code, 0) << printed;
    std::set<std::string> first = hashed();
    // The first build hashed files outside the workspace: the toolchain's
    // and the host program's.
    EXPECT_NE(first, inWorkspace(first));
    write(ws, "src/a.cpp", "int a = 1;\n");
    auto r = run(ws, {"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(hashed(), std::set<std::string>{"src/a.cpp"});
}

TEST_F(WorkspaceIndexTest, ENGINE005_S27_IndexingHashesWithAtMostTheBuildsJThreads) {
    manyFiles(1000, false);
    ASSERT_EQ(run(ws, {"lib"}).exit_code, 0) << printed;
    manyFiles(1000, true);
    auto r = run(ws, {"lib"}, 4);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto s = summary();
    ASSERT_TRUE(s) << printed;
    EXPECT_EQ(s->hashed, 1000u);
    EXPECT_GE(s->threads, 1);
    EXPECT_LE(s->threads, 4);
}

TEST_F(WorkspaceIndexTest, ENGINE005_S28_IndexingProceedsOnOneThreadWhenNoCpuIsFree) {
    manyFiles(1000, false);
    ASSERT_EQ(run(ws, {"lib"}).exit_code, 0) << printed;
    manyFiles(1000, true);
    // Another process holds every CPU of the machine's limit, until the
    // index is complete; the job then gets its CPU.
    CpuSlots other(slots, 16);
    std::optional<CpuGrant> held = other.Acquire(16);
    ASSERT_EQ(held->Cpus().size(), 16u);
    onPrint = [&](const std::string& s) {
        if (s.starts_with("index: ") && s.find(" entries, ") != std::string::npos) held.reset();
    };
    auto r = run(ws, {"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto s = summary();
    ASSERT_TRUE(s) << printed;
    EXPECT_EQ(s->hashed, 1000u);
    EXPECT_EQ(s->threads, 1);
}

TEST_F(WorkspaceIndexTest, ENGINE009_InspectDoesntWriteTheIndex) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    o.cpu_slots_dir = slots;
    auto r = InspectTask(o, "lib", InspectLevel::debug);  // computes fingerprints
    ASSERT_EQ(r.exit_code, 0);
    EXPECT_FALSE(fs::exists(jolt::ident::IndexFileOf(cache, ws)));
}
