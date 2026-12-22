// End-to-end tests of kept fingerprints (IDENT-004): a compile none of whose
// influences or candidate headers changed gets its fingerprint from what an
// earlier build kept, and it is the fingerprint its include record gives.
#include "engine/session.hpp"
#include "ident/hash.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class KeptFingerprintTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;
    std::string savedCheck;
    bool force = false;

    // The Background: lib, with a.cpp, which includes x.h, and b.cpp, which
    // includes y.h; app, whose main.cpp includes x.h; and app built.
    void SetUp() override {
        // The scenarios say what a build without the check does.
        savedCheck = std::string(gopp::os::Getenv("JOLT_CHECK_KEPT").view());
        gopp::os::Unsetenv("JOLT_CHECK_KEPT");
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "keptfp-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("lib/jolt.build", R"(task lib {
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = ["x.h", "y.h"]
  export headers {
    incpaths = ["."]
  }
  use rule.cxx.library
}
)");
        write("lib/x.h", "#pragma once\nint lib_a();\n");
        write("lib/y.h", "#pragma once\nint lib_b();\n");
        write("lib/a.cpp", "#include \"x.h\"\nint lib_a() { return 1; }\n");
        write("lib/b.cpp", "#include \"y.h\"\nint lib_b() { return 2; }\n");
        write("app/jolt.build", R"(task app {
  requires    = [lib]
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
        write("app/main.cpp", "#include \"x.h\"\nint main() { return lib_a() - 1; }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
        if (!savedCheck.empty()) gopp::os::Setenv("JOLT_CHECK_KEPT", savedCheck);
    }
    // The Background's build.
    void built() {
        auto first = run({"app"});
        ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
        ASSERT_EQ(compiled(first), 3u) << printed;
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
        SetModTime(Join(ws, rel), gopp::time::Now().UnixNano() - 3600LL * 1000000000LL);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.kept = true;
        o.force = force;
        o.verbosity = 2;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The executed jobs whose names hold text.
    static std::size_t executed(const SessionResult& r, const std::string& text) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job" && j.name.find(text) != std::string::npos ? 1 : 0;
        return n;
    }
    static std::size_t compiled(const SessionResult& r) { return executed(r, "cxx.compile"); }
    // The debug output's lines about the lookup of the compile of source
    // that hold text; each maps the job's name to the rest of its line.
    std::map<std::string, std::string> lookups(const std::string& source, const std::string& text) const {
        std::map<std::string, std::string> out;
        std::size_t at = 0;
        while (at < printed.size()) {
            std::size_t end = printed.find('\n', at);
            if (end == std::string::npos) end = printed.size();
            const std::string line = printed.substr(at, end - at);
            at = end + 1;
            const std::size_t head = line.find("lookup ");
            if (head == std::string::npos || line.find("cxx.compile") == std::string::npos) continue;
            const std::size_t colon = line.find(": ", head);
            if (colon == std::string::npos) continue;
            const std::string name = line.substr(head + 7, colon - head - 7);
            const std::string rest = line.substr(colon + 2);
            if (name.find(source) == std::string::npos || rest.find(text) == std::string::npos) continue;
            out[name] = rest;
        }
        return out;
    }
    bool usesKept(const std::string& source) const {
        for (const auto& [name, rest] : lookups(source, "kept fingerprint ")) {
            if (rest.ends_with(": hit")) return true;
        }
        return false;
    }
    bool matchesRecord(const std::string& source) const { return !lookups(source, "include record ").empty(); }
    bool noneKept(const std::string& source) const { return !lookups(source, "no fingerprint is kept under its key").empty(); }
    // The name and the kept fingerprint of the compile of source, as the
    // debug output of a build that used it says them.
    std::pair<std::string, std::string> kept(const std::string& source) const {
        auto found = lookups(source, "kept fingerprint ");
        if (found.empty()) return {};
        const std::string rest = found.begin()->second.substr(std::string("kept fingerprint ").size());
        return {found.begin()->first, rest.substr(0, rest.find(':'))};
    }
    // The files that hold the kept fingerprints of the job named name: in
    // the directory of its name, in the workspace's directory of kept/.
    std::vector<std::string> keptFiles(const std::string& name) const {
        std::vector<std::string> out;
        const std::string dir = jolt::ident::Hex(jolt::ident::HashBytes(std::string("fingerprint\0", 12) + name));
        for (const auto& root : ReadDirNames(Join(cache, "kept"))) {
            for (const auto& f : ReadDirNames(Join(cache, "kept", root, dir))) out.push_back(Join(cache, "kept", root, dir, f));
        }
        return out;
    }
};

}  // namespace

TEST_F(KeptFingerprintTest, IDENT004_S01_ABuildWithNothingChangedUsesTheKeptFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    EXPECT_FALSE(usesKept("a.cpp")) << printed;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    for (const char* source : {"a.cpp", "b.cpp", "main.cpp"}) {
        EXPECT_TRUE(usesKept(source)) << source << "\n" << printed;
        EXPECT_FALSE(matchesRecord(source)) << source << "\n" << printed;
    }
}

TEST_F(KeptFingerprintTest, IDENT004_S02_AChangedSourceSendsOnlyItsCompileBackToIncludeRecords) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    write("app/main.cpp", "#include \"x.h\"\nint main() { return lib_a() - 1 + 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
    EXPECT_EQ(compiled(r), 1u) << printed;
    EXPECT_TRUE(usesKept("a.cpp")) << printed;
    EXPECT_TRUE(usesKept("b.cpp")) << printed;
    EXPECT_TRUE(noneKept("main.cpp")) << printed;
    EXPECT_FALSE(usesKept("main.cpp")) << printed;
    // The fingerprint it ran with is kept.
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
    EXPECT_TRUE(usesKept("main.cpp")) << printed;
}

TEST_F(KeptFingerprintTest, IDENT004_S03_AChangedHeaderOfADependencyGivesTheSameResultAsWithoutKeptFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    write("lib/y.h", "#pragma once\nint lib_b();\nint lib_c();\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "b.cpp"), 1u) << printed;
    EXPECT_EQ(compiled(r), 1u) << printed;
    for (const char* source : {"a.cpp", "b.cpp", "main.cpp"}) EXPECT_FALSE(usesKept(source)) << source << "\n" << printed;
    EXPECT_TRUE(matchesRecord("a.cpp")) << printed;
    EXPECT_TRUE(matchesRecord("main.cpp")) << printed;
}

TEST_F(KeptFingerprintTest, IDENT004_S04_AKeptFingerprintWhoseArtifactIsGoneIsLookedUpAgain) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    auto second = run({"app"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    const std::string fp = kept("a.cpp").second;
    ASSERT_EQ(fp.size(), 64u) << printed;
    // And those of the jobs that read it: with the archive's or the
    // program's in the cache, its object isn't needed (ENGINE-004).
    const std::string b = kept("b.cpp").second, m = kept("main.cpp").second;
    for (const auto& two : ReadDirNames(Join(cache, "artifacts"))) {
        for (const auto& a : ReadDirNames(Join(cache, "artifacts", two))) {
            if (a != b && a != m) RemoveAll(Join(cache, "artifacts", two, a));
        }
    }
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "a.cpp"), 1u) << printed;
    EXPECT_EQ(compiled(r), 1u) << printed;
    EXPECT_FALSE(usesKept("a.cpp")) << printed;
}

TEST_F(KeptFingerprintTest, IDENT004_S05_AForcedBuildUsesNoKeptFingerprint) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    force = true;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.link"), 1u) << printed;
    EXPECT_FALSE(usesKept("main.cpp")) << printed;
    // Not the jobs of lib, which wasn't requested (ENGINE-007).
    EXPECT_EQ(compiled(r), 1u) << printed;
    EXPECT_TRUE(usesKept("a.cpp")) << printed;
}

TEST_F(KeptFingerprintTest, IDENT004_S06_KeptFingerprintsThatCantBeReadAreIgnored) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    auto second = run({"app"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    std::size_t overwritten = 0;
    for (const char* source : {"a.cpp", "b.cpp"}) {
        for (const auto& f : keptFiles(kept(source).first)) {
            WriteFile(f, "other bytes");
            ++overwritten;
        }
    }
    ASSERT_EQ(overwritten, 2u) << printed;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(matchesRecord("a.cpp")) << printed;
    EXPECT_TRUE(matchesRecord("b.cpp")) << printed;
    EXPECT_TRUE(usesKept("main.cpp")) << printed;
    auto after = run({"app"});
    ASSERT_EQ(after.exit_code, 0) << errors(after) << printed;
    EXPECT_TRUE(usesKept("a.cpp")) << printed;
    EXPECT_TRUE(usesKept("b.cpp")) << printed;
    EXPECT_FALSE(matchesRecord("a.cpp")) << printed;
}

TEST_F(KeptFingerprintTest, IDENT004_S07_TheCheckFailsABuildWhoseKeptFingerprintIsntTheJobsFingerprint) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    auto second = run({"lib"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    // The kept fingerprint of a.cpp's compile replaced by that of b.cpp's.
    const auto a = kept("a.cpp"), b = kept("b.cpp");
    const auto to = keptFiles(a.first), from = keptFiles(b.first);
    ASSERT_EQ(to.size(), 1u) << printed;
    ASSERT_EQ(from.size(), 1u) << printed;
    ASSERT_NE(a.second, b.second);
    WriteFile(to[0], ReadFile(from[0]));
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"lib"});
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find(a.first), std::string::npos) << e;
    EXPECT_NE(e.find("JOLT_CHECK_KEPT"), std::string::npos) << e;
    EXPECT_NE(e.find(b.second), std::string::npos) << e;  // the kept one
    EXPECT_NE(e.find(a.second), std::string::npos) << e;  // the one computed
    // Without the check the build takes the kept one: the check is what
    // tells.
}

// A changed flag gives another key: the compile is looked up by its include
// records again, and misses (rule 2).
TEST_F(KeptFingerprintTest, IDENT004_AChangedFlagUsesNoKeptFingerprint) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    write("app/jolt.build", R"(task app {
  requires     = [lib]
  cxx.sources  = ["main.cpp"]
  cxx.cxxflags = ["-DOTHER"]
  use rule.cxx.executable
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
    EXPECT_FALSE(usesKept("main.cpp")) << printed;
    EXPECT_TRUE(usesKept("a.cpp")) << printed;
}

// A candidate header that no compile reads still gives another key when it
// changes, and the include records then give the fingerprints they gave
// (rule 2, IDENT-002).
TEST_F(KeptFingerprintTest, IDENT004_AChangedHeaderThatNothingReadsRunsNoCompile) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/z.h", "#pragma once\n");
    write("lib/jolt.build", R"(task lib {
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = ["x.h", "y.h", "z.h"]
  export headers {
    incpaths = ["."]
  }
  use rule.cxx.library
}
)");
    built();
    write("lib/z.h", "#pragma once\n// changed\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r), 0u) << printed;
    EXPECT_FALSE(usesKept("a.cpp")) << printed;
    EXPECT_TRUE(matchesRecord("a.cpp")) << printed;
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_TRUE(usesKept("a.cpp")) << printed;
}
