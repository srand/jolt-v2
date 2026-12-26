// Lookups of the executor (ENGINE-004): a compile's candidate headers and
// the include records matched against them (IDENT-002), shared by the
// compiles that have the same ones and read from the workspace index's
// snapshot (ADR-0019); host programs found once per build (DSL-015).
#include "cache/local.hpp"
#include "engine/discover.hpp"
#include "engine/execute.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class LookupTest : public ::testing::Test {
protected:
    std::string base, ws, cacheDir;
    std::unique_ptr<jolt::cache::LocalCache> cache;
    std::unique_ptr<CpuSlots> cpus;
    std::atomic<int> hostLookups{0};
    jolt::dsl::Config cfg;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "lookup-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cacheDir = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", "workspace {\n}\n");
        write("lib/a.cpp", "#include \"x.h\"\n");
        write("lib/b.cpp", "#include \"y.h\"\n");
        write("lib/x.h", "int x();\n");
        write("lib/y.h", "int y();\n");
        write("lib/z.h", "int z();\n");
        auto opened = jolt::cache::LocalCache::Open(cacheDir);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(opened));
        cache = std::move(std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened));
        cpus = std::make_unique<CpuSlots>(Join(base, "cpus"));
        cfg.name = "linux-amd64-gcc";
        cfg.attrs["os"] = jolt::dsl::Value::String("linux");
        cfg.attrs["arch"] = jolt::dsl::Value::String("amd64");
        cfg.attrs["toolchain"] = jolt::dsl::Value::String("gcc");
        cfg.exec_os = "linux";
        cfg.exec_arch = "amd64";
    }
    void TearDown() override { RemoveAll(base); }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    // An executor whose workspace index holds the workspace as recipe
    // discovery walks it, as a build's does.
    std::unique_ptr<Executor> executor() {
        auto e = std::make_unique<Executor>(
            ws, *cache, *cpus,
            [this](const std::string&, const std::string& name) -> std::optional<jolt::dsl::HostDef> {
                ++hostLookups;
                jolt::dsl::HostDef h;
                h.name = name;
                h.file = "<description>";
                h.evaluated_dirs = std::vector<std::string>{};
                return h;
            },
            [](const std::string&) {});
        e->KeepIndexUnchanged();
        auto& index = e->Index();
        index.ExpectWalk();
        Build b;
        DiscoverOptions o;
        o.root = ws;
        o.on_recipe = [](JobContext&, const std::string&) {};
        o.on_listing = [&](std::optional<jolt::ident::IndexEntry> dir, std::vector<jolt::ident::IndexEntry> entries) {
            index.AddListing(std::move(dir), std::move(entries));
        };
        o.on_error = [&] { index.WalkFailed(); };
        AddDiscovery(b, o);
        EXPECT_TRUE(b.Run().succeeded);
        e->CompleteIndex();
        return e;
    }
    // The compile of source with these candidate headers.
    static jolt::dsl::DeclaredJob compile(const std::string& source, const std::vector<std::string>& headers) {
        jolt::dsl::DeclaredJob job;
        job.id = "lib#" + source;
        job.kind = "cxx.compile";
        job.file = "lib/jolt.build";
        job.pos.line = 3;
        job.pos.col = 5;
        job.inputs.push_back(jolt::dsl::Value::Path(source));
        for (const auto& h : headers) job.inputs.push_back(jolt::dsl::Value::Path(h));
        job.outputs = {source + ".o"};
        job.run = {jolt::dsl::Value::String("-c"), jolt::dsl::Value::Path(source)};
        return job;
    }
    RunRequest request(const jolt::dsl::DeclaredJob& job, bool inspect) {
        RunRequest req;
        req.job = &job;
        req.config = &cfg;
        req.name = "lib@linux-amd64-gcc cxx.compile " + job.outputs.at(0);
        req.task = "lib";
        req.task_dir = "lib";
        req.inspect = inspect;
        req.lookup_only = true;
        return req;
    }
};

}  // namespace

// The base fingerprint covers the candidate headers' paths, sorted, whether
// the compile's influences are shown (jolt inspect) or not.
TEST_F(LookupTest, IDENT002_TheBaseFingerprintIsTheSameWithASharedCandidateList) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto exec = executor();
    auto job = compile("lib/a.cpp", {"lib/z.h", "lib/x.h", "lib/y.h"});
    auto inspected = exec->Run(request(job, true));
    ASSERT_FALSE(inspected.error) << *inspected.error;
    ASSERT_TRUE(inspected.unknown);
    ASSERT_TRUE(inspected.base);
    ASSERT_TRUE(inspected.influences);
    EXPECT_EQ(inspected.influences->candidate_headers, (std::vector<std::string>{"lib/z.h", "lib/x.h", "lib/y.h"}));
    auto looked = exec->Run(request(job, false));
    ASSERT_FALSE(looked.error) << *looked.error;
    ASSERT_TRUE(looked.unknown);
    EXPECT_EQ(looked.fingerprint, *inspected.base);
    // Another executor, whose list isn't shared yet, gives the same.
    auto other = executor();
    EXPECT_EQ(other->Run(request(job, false)).fingerprint, *inspected.base);
}

// A record matches if every header it lists is a candidate with that
// content now; the compiles with the same candidates share their list.
TEST_F(LookupTest, IDENT002_ARecordMatchesOnlyCandidatesWithTheirContentNow) {
    auto exec = executor();
    auto a = compile("lib/a.cpp", {"lib/x.h", "lib/y.h"});
    auto b = compile("lib/b.cpp", {"lib/x.h", "lib/y.h"});
    auto baseA = exec->Run(request(a, true)).base;
    auto baseB = exec->Run(request(b, true)).base;
    ASSERT_TRUE(baseA && baseB);
    const auto x = jolt::ident::ReadHeader{"lib/x.h", jolt::ident::HashBytes("int x();\n")};
    const auto y = jolt::ident::ReadHeader{"lib/y.h", jolt::ident::HashBytes("int y();\n")};
    const auto z = jolt::ident::ReadHeader{"lib/z.h", jolt::ident::HashBytes("int z();\n")};
    const auto staleY = jolt::ident::ReadHeader{"lib/y.h", jolt::ident::HashBytes("int y(int);\n")};
    // z.h isn't a candidate; y.h's content isn't that one.
    cache->AddIncludeRecord(jolt::ident::Hex(*baseA), {x, z});
    cache->AddIncludeRecord(jolt::ident::Hex(*baseA), {staleY});
    auto r = exec->Run(request(a, true));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_TRUE(r.unknown);
    cache->AddIncludeRecord(jolt::ident::Hex(*baseA), {x});
    cache->AddIncludeRecord(jolt::ident::Hex(*baseB), {y});
    r = exec->Run(request(a, true));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_FALSE(r.unknown);
    EXPECT_EQ(r.include_record, (std::vector<jolt::ident::ReadHeader>{x}));
    EXPECT_EQ(r.fingerprint, jolt::ident::CompileFingerprint(*baseA, {x}));
    r = exec->Run(request(b, true));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.include_record, (std::vector<jolt::ident::ReadHeader>{y}));
    EXPECT_EQ(r.fingerprint, jolt::ident::CompileFingerprint(*baseB, {y}));
}

// Candidate headers that are a list in runs, as a task's headers with its
// dependencies' are (DSL-009): a compile with no kept fingerprint is
// looked up, with the base fingerprint and the record of a compile that
// lists the same headers itself, without that list being made.
TEST_F(LookupTest, IDENT002_ASharedCandidateListInRunsIsntMadeForALookup) {
    auto path = [](int k) { return jolt::dsl::Value::Path("lib/h" + std::to_string(k) + ".h"); };
    std::vector<jolt::dsl::Value> first, second;
    for (int k = 0; k < 100; ++k) first.push_back(path(k));
    for (int k = 50; k < 200; ++k) second.push_back(path(k));
    // 0 to 49 of the first, then the second, as KeepLastOf leaves them.
    std::vector<std::string> headers;
    for (int k = 0; k < 200; ++k) {
        headers.push_back("lib/h" + std::to_string(k) + ".h");
        write(headers.back(), "int h" + std::to_string(k) + "();\n");
    }
    auto exec = executor();
    auto listed = compile("lib/a.cpp", headers);
    jolt::dsl::CowVector<jolt::dsl::Value> a(first), b(second);
    jolt::dsl::CowVector<jolt::dsl::Value> merged = jolt::dsl::KeepLastOf({&a, &b});
    ASSERT_NE(merged.Pieces(), nullptr);
    ASSERT_TRUE(merged.Pieces()->InRuns());
    auto shared = compile("lib/a.cpp", {});
    shared.inputs = jolt::dsl::ValueList({jolt::dsl::Value::Path("lib/a.cpp")}, merged);

    auto base = exec->Run(request(listed, false));
    ASSERT_FALSE(base.error) << *base.error;
    ASSERT_TRUE(base.unknown);
    auto looked = exec->Run(request(shared, false));
    ASSERT_FALSE(looked.error) << *looked.error;
    EXPECT_TRUE(looked.unknown);
    EXPECT_EQ(looked.fingerprint, base.fingerprint);
    // A record of headers in both runs, the first and the last of the
    // sorted ones among them, and one of a header that isn't a candidate.
    const auto h = [](int k) {
        return jolt::ident::ReadHeader{"lib/h" + std::to_string(k) + ".h", jolt::ident::HashBytes("int h" + std::to_string(k) + "();\n")};
    };
    const auto z = jolt::ident::ReadHeader{"lib/z.h", jolt::ident::HashBytes("int z();\n")};
    const jolt::ident::Digest baseFingerprint = looked.fingerprint;
    const std::vector<jolt::ident::ReadHeader> record{h(0), h(49), h(50), h(99), h(199)};
    cache->AddIncludeRecord(jolt::ident::Hex(baseFingerprint), {h(0), z});
    cache->AddIncludeRecord(jolt::ident::Hex(baseFingerprint), record);
    looked = exec->Run(request(shared, false));
    ASSERT_FALSE(looked.error) << *looked.error;
    EXPECT_FALSE(looked.unknown);
    EXPECT_EQ(looked.fingerprint, jolt::ident::CompileFingerprint(baseFingerprint, record));
    EXPECT_EQ(looked.fingerprint, exec->Run(request(listed, false)).fingerprint);
    EXPECT_FALSE(merged.Pieces()->Made());
    // Shown (jolt inspect), its candidates are listed in the job's order.
    auto inspected = exec->Run(request(shared, true));
    ASSERT_FALSE(inspected.error) << *inspected.error;
    ASSERT_TRUE(inspected.influences);
    EXPECT_EQ(inspected.influences->candidate_headers, headers);
    EXPECT_FALSE(merged.Pieces()->Made());
}

// A candidate header that can't be read fails every compile that has it,
// with the same error, the first one in the job's order.
TEST_F(LookupTest, IDENT002_ACandidateThatCantBeReadFailsTheLookup) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto exec = executor();
    auto a = compile("lib/a.cpp", {"lib/x.h", "lib/gone.h", "lib/also-gone.h"});
    auto b = compile("lib/b.cpp", {"lib/x.h", "lib/gone.h", "lib/also-gone.h"});
    for (const auto* job : {&a, &b}) {
        for (bool inspect : {true, false}) {
            auto r = exec->Run(request(*job, inspect));
            ASSERT_TRUE(r.error);
            EXPECT_EQ(*r.error, "lib/jolt.build:3:5: the header lib/gone.h can't be read");
        }
    }
}

TEST_F(LookupTest, IDENT002_AnUnreadableCandidateInTheSnapshotFailsTheLookup) {
    JOLT_SKIP_LINUX_WORKSPACE();
    if (gopp::os::Geteuid() == 0) GTEST_SKIP() << "root can read any file";
    write("lib/secret.h", "int s();\n");
    ASSERT_TRUE(Chmod(Join(ws, "lib/secret.h"), 0));
    auto exec = executor();
    auto a = compile("lib/a.cpp", {"lib/x.h", "lib/secret.h", "lib/gone.h"});
    for (int k = 0; k < 2; ++k) {
        auto r = exec->Run(request(a, false));
        ASSERT_TRUE(r.error);
        EXPECT_EQ(*r.error, "lib/jolt.build:3:5: the header lib/secret.h can't be read");
    }
    ASSERT_TRUE(Chmod(Join(ws, "lib/secret.h"), 0644));
}

// A host program is found, identified and its dirs resolved once per build
// for each configuration, however many jobs use it (DSL-015).
TEST_F(LookupTest, DSL015_AHostProgramIsFoundOncePerBuild) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto exec = executor();
    auto job = [](const std::string& out) {
        jolt::dsl::DeclaredJob j;
        j.id = "lib#" + out;
        j.kind = "job";
        j.file = "lib/jolt.build";
        j.hosts = {"sh"};
        j.outputs = {out};
        j.run = {jolt::dsl::Value::String("sh"), jolt::dsl::Value::String("-c"), jolt::dsl::Value::String("true")};
        return j;
    };
    auto one = job("one"), two = job("two");
    auto r1 = exec->Run(request(one, true));
    auto r2 = exec->Run(request(two, true));
    ASSERT_FALSE(r1.error) << *r1.error;
    ASSERT_FALSE(r2.error) << *r2.error;
    EXPECT_EQ(hostLookups.load(), 1);
    ASSERT_TRUE(r1.influences && r2.influences);
    EXPECT_EQ(r1.influences->hosts, r2.influences->hosts);
    EXPECT_EQ(r1.influences->store_hosts, r2.influences->store_hosts);
    // A configuration with other attributes finds it again.
    jolt::dsl::Config debug = cfg;
    debug.attrs["debug"] = jolt::dsl::Value::String("yes");
    auto req = request(one, true);
    req.config = &debug;
    ASSERT_FALSE(exec->Run(req).error);
    EXPECT_EQ(hostLookups.load(), 2);
    // A host program that isn't defined is an error each time.
    auto three = job("three");
    three.hosts = {"nope"};
    EXPECT_TRUE(exec->Run(request(three, true)).error);
}
