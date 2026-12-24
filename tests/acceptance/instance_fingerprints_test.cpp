// End-to-end tests of a task instance's kept fingerprints (IDENT-005): a
// task instance whose jobs are C++ compiles, archives and links, and none
// of what computing their fingerprints read changed, gets them from what an
// earlier build kept, without a lookup of any of its jobs.
#include "cache/local.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "ident/hash.hpp"
#include "keep/store.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class InstanceFingerprintsTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;
    std::string savedCheck;
    bool force = false;
    bool evaluate = false;
    std::optional<std::string> salt;
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;
    // The jobs whose lookups were made, by name, in order.
    gopp::sync::Mutex lookedMu;
    std::vector<std::string> looked;
    // The jobs declared with what executing them needs, by name; and what
    // a test does as one is.
    std::vector<std::string> declared;
    std::function<void(const std::string&)> onDeclared;

    // The Background: lib, with a.cpp, which includes x.h, and b.cpp, which
    // includes y.h; app, whose main.cpp includes x.h; and app built.
    void SetUp() override {
        // The scenarios say what a build without the check does.
        savedCheck = std::string(gopp::os::Getenv("JOLT_CHECK_KEPT").view());
        gopp::os::Unsetenv("JOLT_CHECK_KEPT");
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "instfp-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
    // A task "gen" whose job, of a rule of the workspace, copies gen.h.in
    // to the header gen.h, and which app requires: gen.h is a candidate
    // header of the compile of main.cpp, which doesn't include it (S09,
    // S10); built, with the Background's tasks.
    void withGen() {
        HelperOnPath();  // host jolttest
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
        write("build/rules/gen.rules", R"(host jolttest

rule gen.header {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["gen.h"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/gen.h"]
  }
  provide headers += outputs(".h")
}
)");
        write("gen/jolt.build", R"(task gen {
  g = use rule.gen.header
  gen.file = "gen.h.in"
  export headers {
    files = g.headers
  }
}
)");
        write("gen/gen.h.in", "#define GEN 1\n");
        write("app/jolt.build", R"(task app {
  requires    = [lib, gen]
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
        auto first = run({"app"});
        ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
        ASSERT_EQ(executed(first, "cxx.compile"), 3u) << printed;
        ASSERT_TRUE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("app")))) << printed;
        ASSERT_FALSE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("gen")))) << printed;
    }
    // The Background's build.
    void built() {
        auto first = run({"app"});
        ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
        ASSERT_EQ(executed(first, "cxx.compile"), 3u) << printed;
        ASSERT_TRUE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("lib")))) << printed;
        ASSERT_TRUE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("app")))) << printed;
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
        SetModTime(Join(ws, rel), gopp::time::Now().UnixNano() - 3600LL * 1000000000LL);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        looked.clear();
        declared.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.kept = true;
        o.force = force;
        o.evaluate = evaluate;
        if (salt) o.salt = *salt;
        if (environment) o.environment = *environment;
        o.verbosity = 2;
        o.print = [this](const std::string& s) { printed += s; };
        o.before_lookup = [this](const std::string& name) {
            std::lock_guard lock(lookedMu);
            looked.push_back(name);
        };
        o.declared = [this](const std::string& name) {
            {
                std::lock_guard lock(lookedMu);
                declared.push_back(name);
            }
            if (onDeclared) onDeclared(name);
        };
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
    std::vector<std::string> lines() const {
        std::vector<std::string> out;
        std::size_t at = 0;
        while (at < printed.size()) {
            std::size_t end = printed.find('\n', at);
            if (end == std::string::npos) end = printed.size();
            out.push_back(printed.substr(at, end - at));
            at = end + 1;
        }
        return out;
    }
    // What the debug output says of the kept fingerprints of task's
    // instance: the rest of its line, or nothing.
    std::string says(const std::string& task) const {
        const std::string head = "kept: " + instance(task) + ": its kept fingerprints ";
        for (const auto& l : lines()) {
            if (auto at = l.find(head); at != std::string::npos) return l.substr(at + head.size());
        }
        return {};
    }
    bool uses(const std::string& task) const { return says(task) == "are used"; }
    // Whether it says that they aren't used, for a reason that holds why.
    bool usesNoneBecause(const std::string& task, const std::string& why) const {
        const std::string s = says(task);
        return s.starts_with("aren't used because ") && s.find(why) != std::string::npos;
    }
    // The lookups made of the jobs of task's instance whose names hold text.
    std::size_t lookedUp(const std::string& task, const std::string& text = "") {
        std::lock_guard lock(lookedMu);
        std::size_t n = 0;
        for (const auto& name : looked) n += name.starts_with(instance(task) + " ") && name.find(text) != std::string::npos ? 1 : 0;
        return n;
    }
    // The jobs of task's instance that were declared with what executing
    // them needs, whose names hold text.
    std::size_t declaredOf(const std::string& task, const std::string& text = "") {
        std::lock_guard lock(lookedMu);
        std::size_t n = 0;
        for (const auto& name : declared) n += name.starts_with(instance(task) + " ") && name.find(text) != std::string::npos ? 1 : 0;
        return n;
    }
    // The jobs the build's output counts as hits (ENGINE-006).
    std::set<std::string> hits() const {
        std::set<std::string> out;
        for (const auto& l : lines()) {
            const std::size_t head = l.find("succeeded lookup ");
            if (head == std::string::npos || !l.contains(": hit")) continue;
            out.insert(l.substr(head + 17, l.find(": hit") - head - 17));
        }
        return out;
    }
    // Where this program's builds keep fingerprints: in the workspace's
    // directory of kept/, as this build of Jolt.
    jolt::keep::Store store() const {
        auto [exe, err] = gopp::os::Executable();
        return jolt::keep::Store(cache, ws, *jolt::ident::HashFile(exe.str()));
    }
    static std::string instance(const std::string& task) { return task + "@linux-amd64-gcc"; }
    // Removes the kept fingerprints of the task instances, not those of
    // their jobs' keys (IDENT-004).
    void removeKept() {
        for (const char* task : {"lib", "app"}) gopp::os::Remove(jolt::engine::InstanceFingerprintsFile(store(), instance(task)));
    }
    // The most recently used record of task's instance.
    jolt::engine::InstanceFingerprints record(const std::string& task) const {
        auto all = jolt::engine::ReadInstanceFingerprints(store(), instance(task));
        if (!all || all->empty()) return {};
        return all->front();
    }
    // Gives the record of task's instance another hash for each of its
    // lists of candidate headers, and keeps it as one whose lists were
    // found the same, with the directories as they were.
    void markFound(const std::string& task) {
        auto records = jolt::engine::ReadInstanceFingerprints(store(), instance(task));
        ASSERT_TRUE(records.has_value());
        for (auto& j : records->front().jobs) {
            if (j.candidates) j.candidates = jolt::ident::HashBytes("another list");
        }
        jolt::engine::WriteInstanceFingerprints(store(), instance(task), *records);
        auto lists = jolt::engine::ReadVerifiedLists(store());
        ASSERT_TRUE(lists.has_value());
        lists->records.at(instance(task)).record = jolt::engine::ListsRecord(records->front());
        jolt::engine::WriteVerifiedLists(store(), *lists);
    }
    // Removes every artifact of the local cache but those of keep.
    void removeArtifactsBut(const std::set<std::string>& keep) {
        for (const auto& two : ReadDirNames(Join(cache, "artifacts"))) {
            for (const auto& a : ReadDirNames(Join(cache, "artifacts", two))) {
                if (!keep.contains(a)) RemoveAll(Join(cache, "artifacts", two, a));
            }
        }
    }
    std::string fingerprintOf(const std::string& task, const std::string& job) const {
        for (const auto& j : record(task).jobs) {
            if (j.name.find(job) != std::string::npos) return jolt::ident::Hex(j.fingerprint);
        }
        return {};
    }
};

}  // namespace

TEST_F(InstanceFingerprintsTest, IDENT005_S01_ABuildWithNothingChangedLooksUpNoJob) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    // The build before it, whose jobs all hit, looked up one by one.
    removeKept();
    auto before = run({"app"});
    ASSERT_EQ(before.exit_code, 0) << errors(before) << printed;
    ASSERT_EQ(executed(before, ""), 0u) << printed;
    EXPECT_FALSE(uses("lib")) << printed;
    EXPECT_GT(lookedUp("lib"), 0u) << printed;
    const auto hitBefore = hits();
    ASSERT_FALSE(hitBefore.empty()) << printed;
    const std::string summary = before.summary;
    EXPECT_EQ(declaredOf("lib"), 3u) << printed;
    EXPECT_EQ(declaredOf("app"), 2u) << printed;

    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_EQ(lookedUp("lib"), 0u) << printed;
    EXPECT_EQ(lookedUp("app"), 0u) << printed;
    // Nor is a job of theirs declared with what executing it needs (rule 3);
    // the build before it declared each.
    EXPECT_EQ(declaredOf("lib"), 0u) << printed;
    EXPECT_EQ(declaredOf("app"), 0u) << printed;
    // Nor a line of a lookup (rule 12).
    EXPECT_EQ(printed.find("kept fingerprint "), std::string::npos) << printed;
    EXPECT_EQ(printed.find("include record"), std::string::npos) << printed;
    EXPECT_EQ(hits(), hitBefore) << printed;
    EXPECT_EQ(r.summary, summary);
    // What it places is what the build before it placed (rule 5).
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")));
}

TEST_F(InstanceFingerprintsTest, IDENT005_S02_AChangedSourceSendsOnlyItsTaskInstanceBackToLookups) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    write("app/main.cpp", "#include \"x.h\"\nint main() { return lib_a() - 1 + 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.compile"), 1u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_EQ(lookedUp("lib"), 0u) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "main.cpp")) << printed;
    EXPECT_GT(lookedUp("app", "main.cpp"), 0u) << printed;
    // The fingerprints it ran with are kept.
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S03_AChangedHeaderOfADependencyGivesTheSameResultAsWithoutKeptFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    write("lib/y.h", "#pragma once\nint lib_b();\nint lib_c();\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "b.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "a.cpp"), 0u) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 0u) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "a list of candidate headers changed")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "a list of candidate headers changed")) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S04_ATaskInstanceThatReadsTheOutputOfAChangedOneIsLookedUpJobByJobWithoutWaiting) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    write("lib/a.cpp", "#include \"x.h\"\nint lib_a() { return 1 + 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "a.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.archive"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.link"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.compile"), 1u) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "a.cpp")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "\"" + instance("lib") + "\" doesn't use its own")) << printed;
    // The lookup of main.cpp's compile was made before a.cpp's compile ended.
    EXPECT_GT(lookedUp("app", "main.cpp"), 0u) << printed;
    const std::size_t lookup = printed.find("lookup " + instance("app") + " cxx.compile main.cpp.o: ");
    const std::size_t compile = printed.find("succeeded " + instance("lib") + " cxx.compile a.cpp.o");
    ASSERT_NE(lookup, std::string::npos) << printed;
    ASSERT_NE(compile, std::string::npos) << printed;
    EXPECT_LT(lookup, compile) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S05_KeptFingerprintsWhoseArtifactIsGoneArentUsed) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    // Every artifact but those of the compiles of b.cpp and main.cpp: that
    // of a.cpp's compile, and those of the jobs that read its output.
    const std::string b = fingerprintOf("lib", "b.cpp"), m = fingerprintOf("app", "main.cpp");
    ASSERT_EQ(b.size(), 64u);
    ASSERT_EQ(m.size(), 64u);
    removeArtifactsBut({b, m});
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "a.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.compile"), 1u) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "isn't in the local cache")) << printed;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")));
}

// A job of a task instance that uses its kept fingerprints is executed
// after all when its artifact, which the local cache had when the record
// was matched, is found corrupt as its files are to be placed (CACHE-001
// rules 11 to 13): its task instance's jobs are declared then, with what
// executing one needs, and those of the task instance it requires aren't.
TEST_F(InstanceFingerprintsTest, IDENT005_AJobWhoseArtifactIsFoundCorruptAtItsLookupIsDeclaredAndRunsAgain) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    const std::string fp = fingerprintOf("app", "cxx.link");
    ASSERT_EQ(fp.size(), 64u);
    const std::string files = Join(cache, "artifacts", fp.substr(0, 2), fp, "files");
    std::string program;
    for (const auto& rel : WalkTree(files)) {
        if (IsRegular(Join(files, rel))) program = Join(files, rel);
    }
    ASSERT_FALSE(program.empty()) << files;
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    {
        // Changed in place, once it is given the write permission it
        // hasn't (CACHE-001 rule 17).
        ASSERT_TRUE(Chmod(program, 0755));
        auto [f, err] = gopp::os::OpenFile(program, gopp::os::O_RDWR_, 0);
        ASSERT_FALSE(err) << err.Error().view();
        f->WriteAt(gopp::as_bytes(std::string_view("corrupt")), 0);
        f->Close();
    }
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_NE(printed.find("corrupt"), std::string::npos) << printed;
    EXPECT_EQ(executed(r, "cxx.link"), 1u) << printed;
    EXPECT_EQ(executed(r, ""), 1u) << printed;
    EXPECT_EQ(declaredOf("app"), 2u) << printed;
    EXPECT_EQ(declaredOf("lib"), 0u) << printed;
    // The program it placed is the one its link wrote again.
    const std::string placed = ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app"));
    EXPECT_TRUE(placed.starts_with("\x7f" "ELF")) << placed.substr(0, 8);
    // And the next build, with nothing changed, executes nothing.
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
    EXPECT_EQ(declaredOf("app"), 0u) << printed;
}

// A job that runs after all, because the local cache lost the artifact of
// a job whose output it reads since its task instance's record was
// matched, gets that job run again too: a compile, declared then with the
// headers staged for it.
TEST_F(InstanceFingerprintsTest, IDENT005_ACompileWhoseArtifactIsGoneWhenItsLinkRunsAgainIsDeclaredAndRunsAgain) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    const std::string link = fingerprintOf("app", "cxx.link"), compile = fingerprintOf("app", "cxx.compile");
    ASSERT_EQ(link.size(), 64u);
    ASSERT_EQ(compile.size(), 64u);
    const std::string files = Join(cache, "artifacts", link.substr(0, 2), link, "files");
    std::string program;
    for (const auto& rel : WalkTree(files)) {
        if (IsRegular(Join(files, rel))) program = Join(files, rel);
    }
    ASSERT_FALSE(program.empty()) << files;
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    {
        ASSERT_TRUE(Chmod(program, 0755));
        auto [f, err] = gopp::os::OpenFile(program, gopp::os::O_RDWR_, 0);
        ASSERT_FALSE(err) << err.Error().view();
        f->WriteAt(gopp::as_bytes(std::string_view("corrupt")), 0);
        f->Close();
    }
    // The compile's artifact goes as app's jobs are declared for the link.
    bool removed = false;
    onDeclared = [&](const std::string&) {
        if (removed) return;
        removed = true;
        RemoveAll(Join(cache, "artifacts", compile.substr(0, 2), compile));
    };
    auto r = run({"app"});
    onDeclared = nullptr;
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_TRUE(removed);
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.link"), 1u) << printed;
    EXPECT_EQ(executed(r, ""), 2u) << printed;
    EXPECT_EQ(declaredOf("app"), 2u) << printed;
    EXPECT_EQ(declaredOf("lib"), 0u) << printed;
    const std::string placed = ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app"));
    EXPECT_TRUE(placed.starts_with("\x7f" "ELF")) << placed.substr(0, 8);
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
}

// Rule 3: the lists of candidate headers are compared against the
// workspace index. A build that finds a record's lists the same keeps
// that, with the directories that hold the lists' files as the workspace
// index has them; the next build, in which they are the same, doesn't go
// through the lists again: a record whose list's hash is another one, and
// is kept as found the same, is used.
TEST_F(InstanceFingerprintsTest, IDENT005_ListsFoundTheSameArentComparedAgainWhileTheirDirectoriesAreTheSame) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    EXPECT_FALSE(jolt::engine::ReadVerifiedLists(store())) << "the first build compares no list";
    auto second = run({"app"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    ASSERT_TRUE(uses("lib")) << printed;
    auto lists = jolt::engine::ReadVerifiedLists(store());
    ASSERT_TRUE(lists.has_value());
    // The headers of both are lib's.
    EXPECT_EQ(lists->dirs, std::vector<std::string>{"lib"});
    for (const char* task : {"lib", "app"}) {
        const auto& found = lists->records.at(instance(task));
        EXPECT_EQ(found.record, jolt::engine::ListsRecord(record(task))) << task;
        EXPECT_EQ(found.dirs, std::vector<std::uint32_t>{0}) << task;
        EXPECT_TRUE(found.producers.empty()) << task;
    }
    markFound("lib");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    // A file that changes in another directory changes none of theirs.
    write("notes.txt", "a file no job reads\n");
    write("app/notes.txt", "another\n");
    auto elsewhere = run({"app"});
    ASSERT_EQ(elsewhere.exit_code, 0) << errors(elsewhere) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    // Without what is kept of it, the list is compared, and isn't the
    // record's.
    gopp::os::Remove(jolt::engine::VerifiedListsFile(store()));
    auto compared = run({"app"});
    ASSERT_EQ(compared.exit_code, 0) << errors(compared) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "a list of candidate headers changed")) << printed;
}

// A file that changes below a directory of a list's files, whichever it
// is, makes the directory another one in the workspace index: the lists
// are compared again, and kept with the directory as it is then.
TEST_F(InstanceFingerprintsTest, IDENT005_ADirectoryOfAListsFilesThatChangesComparesTheListsAgain) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    auto before = jolt::engine::ReadVerifiedLists(store());
    ASSERT_TRUE(before.has_value());
    markFound("lib");
    write("lib/doc/notes.txt", "a file no job reads\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "a list of candidate headers changed")) << printed;
    // And an unchanged record's lists are found the same with the
    // directory as it is now.
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    auto after = jolt::engine::ReadVerifiedLists(store());
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->records.at(instance("lib")).record, jolt::engine::ListsRecord(record("lib")));
    EXPECT_NE(after->records.at(instance("lib")).content, before->records.at(instance("lib")).content);
    EXPECT_NE(after->records.at(instance("app")).content, before->records.at(instance("app")).content);
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
}

// A header that changes changes its directory in the workspace index: with
// the lists kept as found the same, the result is S03's.
TEST_F(InstanceFingerprintsTest, IDENT005_AHeaderThatChangesAfterItsListsWereFoundTheSameIsRead) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    ASSERT_TRUE(uses("lib")) << printed;
    ASSERT_TRUE(jolt::engine::ReadVerifiedLists(store()).has_value());
    write("lib/y.h", "#pragma once\nint lib_b();\nint lib_c();\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "b.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "a.cpp"), 0u) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 0u) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "a list of candidate headers changed")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "a list of candidate headers changed")) << printed;
}

// A header in a directory the workspace index's walk doesn't list, such as
// a hidden one, is in no directory of the index: the lists that hold it
// are compared in every build, and a change to it is found.
TEST_F(InstanceFingerprintsTest, IDENT005_ListsWithAHeaderTheWorkspaceIndexDoesntListAreAlwaysCompared) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", R"(task lib {
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = ["x.h", "y.h", ".more/z.h"]
  export headers {
    incpaths = ["."]
  }
  use rule.cxx.library
}
)");
    write("lib/.more/z.h", "#pragma once\nint lib_z();\n");
    write("lib/b.cpp", "#include \"y.h\"\n#include \".more/z.h\"\nint lib_b() { return 2; }\n");
    built();
    for (int k = 0; k < 2; ++k) {
        ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
        EXPECT_TRUE(uses("lib")) << printed;
        EXPECT_TRUE(uses("app")) << printed;
        auto lists = jolt::engine::ReadVerifiedLists(store());
        EXPECT_TRUE(!lists || (!lists->records.contains(instance("lib")) && !lists->records.contains(instance("app")))) << k;
    }
    write("lib/.more/z.h", "#pragma once\nint lib_z();\nint lib_zz();\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "b.cpp"), 1u) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "a list of candidate headers changed")) << printed;
}

// The lists of a record with a generated header aren't compared again
// either, while the artifact the header was read in holds the same files:
// not once the local cache holds another artifact under the generating
// job's fingerprint, as when it was removed and the job ran again with
// another result.
TEST_F(InstanceFingerprintsTest, IDENT005_ListsWithAGeneratedHeaderArentComparedAgainWhileItsArtifactHoldsTheSame) {
    JOLT_SKIP_LINUX_WORKSPACE();
    withGen();
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    ASSERT_TRUE(uses("app")) << printed;
    auto lists = jolt::engine::ReadVerifiedLists(store());
    ASSERT_TRUE(lists.has_value());
    ASSERT_EQ(lists->records.at(instance("app")).producers.size(), 1u);
    const std::string fp = jolt::ident::Hex(lists->records.at(instance("app")).producers.front().first);
    markFound("app");
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    // The artifact again, with another gen.h.
    {
        auto opened = jolt::cache::LocalCache::Open(cache);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(opened)) << std::get<std::string>(opened);
        auto& lc = *std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened);
        auto read = lc.Read(fp, false);
        ASSERT_TRUE(std::holds_alternative<jolt::cache::Artifact>(read)) << std::get<std::string>(read);
        const auto artifact = std::get<jolt::cache::Artifact>(read);
        ASSERT_EQ(artifact.files.size(), 1u);
        RemoveAll(Join(cache, "artifacts", fp.substr(0, 2), fp));
        const std::string src = Join(Dir(ws), "again");
        WriteFile(Join(src, artifact.files.front().path), "#define GEN 2\n");
        auto err = lc.Store(fp, src, {artifact.files.front().path}, artifact.output);
        ASSERT_FALSE(err) << *err;
    }
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "a list of candidate headers changed")) << printed;
}

// A generated header of a list is read in the artifact of the job that
// generates it: a record whose lists were found the same is compared
// again when the local cache no longer has that artifact, as it is without
// what is kept of the lists.
TEST_F(InstanceFingerprintsTest, IDENT005_ListsWithAGeneratedHeaderAreComparedAgainWhenItsArtifactIsGone) {
    JOLT_SKIP_LINUX_WORKSPACE();
    withGen();
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    ASSERT_TRUE(uses("app")) << printed;
    auto lists = jolt::engine::ReadVerifiedLists(store());
    ASSERT_TRUE(lists.has_value());
    const auto& found = lists->records.at(instance("app"));
    ASSERT_EQ(found.producers.size(), 1u);
    // Found the same again, with the artifact there.
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    ASSERT_TRUE(uses("app")) << printed;
    const std::string fp = jolt::ident::Hex(found.producers.front().first);
    ASSERT_TRUE(IsDir(Join(cache, "artifacts", fp.substr(0, 2), fp)));
    RemoveAll(Join(cache, "artifacts", fp.substr(0, 2), fp));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "a list of candidate headers changed")) << printed;
    // The job that generates the header runs again, and no compile or
    // link: main.cpp's fingerprint, known once the header is there, is
    // found in the cache.
    std::vector<std::string> ran;
    for (const auto& l : lines()) {
        if (l.starts_with("run ")) ran.push_back(l.substr(4));
    }
    EXPECT_EQ(ran, std::vector<std::string>{instance("gen") + " job gen.h"}) << printed;
    // And the lists are found the same again.
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    EXPECT_TRUE(uses("app")) << printed;
}

// Rule 13: with the check the lists are compared anyway, and a list that
// was kept as found the same and isn't fails the build.
TEST_F(InstanceFingerprintsTest, IDENT005_TheCheckFailsABuildWhoseListFoundTheSameIsntTheSame) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    markFound("lib");
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"app"});
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("JOLT_CHECK_KEPT: the list of candidate headers of its job " + instance("lib") + " cxx.compile"), std::string::npos)
        << errors(r) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S06_AForcedBuildUsesNoKeptFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    force = true;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
    EXPECT_EQ(executed(r, "cxx.link"), 1u) << printed;
    EXPECT_FALSE(uses("app")) << printed;
    // Not the jobs of lib, which wasn't requested (ENGINE-007).
    EXPECT_EQ(executed(r, "cxx.compile"), 1u) << printed;
    // What a forced build ran is what the next build finds.
    force = false;
    auto after = run({"app"});
    ASSERT_EQ(after.exit_code, 0) << errors(after) << printed;
    EXPECT_EQ(executed(after, ""), 0u) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S07_KeptFingerprintsThatCantBeReadAreIgnored) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    const std::string file = jolt::engine::InstanceFingerprintsFile(store(), instance("lib"));
    ASSERT_TRUE(IsRegular(file)) << file;
    ASSERT_TRUE(WriteFile(file, "other bytes"));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_FALSE(uses("lib")) << printed;
    EXPECT_GT(lookedUp("lib", "a.cpp"), 0u) << printed;
    EXPECT_GT(lookedUp("lib", "b.cpp"), 0u) << printed;
    auto after = run({"app"});
    ASSERT_EQ(after.exit_code, 0) << errors(after) << printed;
    EXPECT_EQ(executed(after, ""), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_EQ(lookedUp("lib"), 0u) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S08_TheCheckFailsABuildWhoseKeptFingerprintIsntTheJobsFingerprint) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    // The kept fingerprint of a.cpp's compile replaced by that of b.cpp's.
    const auto st = store();
    auto all = jolt::engine::ReadInstanceFingerprints(st, instance("lib"));
    ASSERT_TRUE(all.has_value());
    ASSERT_EQ(all->size(), 1u);
    std::string job, was, other;
    for (const auto& j : all->front().jobs) {
        if (j.name.find("b.cpp") != std::string::npos) other = jolt::ident::Hex(j.fingerprint);
    }
    for (auto& j : all->front().jobs) {
        if (j.name.find("a.cpp") == std::string::npos) continue;
        job = j.name;
        was = jolt::ident::Hex(j.fingerprint);
        for (const auto& o : all->front().jobs) {
            if (o.name.find("b.cpp") != std::string::npos) j.fingerprint = o.fingerprint;
        }
    }
    ASSERT_FALSE(job.empty());
    ASSERT_NE(was, other);
    jolt::engine::WriteInstanceFingerprints(st, instance("lib"), *all);
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"lib"});
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find(job), std::string::npos) << e;
    EXPECT_NE(e.find("JOLT_CHECK_KEPT"), std::string::npos) << e;
    EXPECT_NE(e.find(other), std::string::npos) << e;  // the kept one
    EXPECT_NE(e.find(was), std::string::npos) << e;    // the one computed
}

// Rule 1: with the check, a build whose kept fingerprints are the jobs'
// succeeds, and says that they are used.
TEST_F(InstanceFingerprintsTest, IDENT005_TheCheckPassesABuildWhoseKeptFingerprintsAreTheJobs) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"app"});
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    // Declared and looked up job by job too (rule 13).
    EXPECT_GT(lookedUp("lib", "a.cpp"), 0u) << printed;
}

// Rule 7: a task instance with a job that isn't a C++ compile, archive or
// link has no kept fingerprints, nor says anything of them; one that reads
// its output uses its own while its jobs' fingerprints are the same (rule 4).
TEST_F(InstanceFingerprintsTest, IDENT005_ATaskInstanceWithAnotherKindOfJobHasNone) {
    JOLT_SKIP_LINUX_WORKSPACE();
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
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
    write("build/rules/gen.rules", R"(host jolttest

rule gen.header {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["gen.h"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/gen.h"]
  }
  provide headers += outputs(".h")
}
)");
    write("mixed/jolt.build", R"(task mixed {
  g = use rule.gen.header
  gen.file = "gen.h.in"
  use rule.cxx.library { use g }
  cxx.sources = ["mixed.cpp"]
  cxx.headers = ["mixed.h"]
  export headers {
    incpaths = ["."]
  }
}
)");
    write("mixed/gen.h.in", "#define MIXED_GEN 1\n");
    write("mixed/mixed.h", "int mixed();\n");
    write("mixed/mixed.cpp", "#include \"mixed.h\"\nint mixed() { return 7; }\n");
    write("app/jolt.build", R"(task app {
  requires    = [lib, mixed]
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
    write("app/main.cpp", "#include \"x.h\"\n#include \"mixed.h\"\nint main() { return lib_a() - 1 + mixed() - 7; }\n");
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_TRUE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("lib"))));
    EXPECT_FALSE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("mixed"))));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_EQ(says("mixed"), "") << printed;
    // Its record is of the compile that ran once the header a job
    // generates was there, and names that job and the archive: their
    // fingerprints are computed for it, by their lookups (rule 4).
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_EQ(lookedUp("app"), 0u) << printed;
    EXPECT_GT(lookedUp("mixed"), 0u) << printed;
}

TEST_F(InstanceFingerprintsTest, IDENT005_S09_AJobOfAnotherKindWithTheSameFingerprintLeavesItsReadersTheirs) {
    JOLT_SKIP_LINUX_WORKSPACE();
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    withGen();
    if (HasFatalFailure()) return;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_EQ(says("gen"), "") << printed;
    EXPECT_EQ(lookedUp("app"), 0u) << printed;
    // The record names the job, with the fingerprint its lookup gives.
    bool names = false;
    for (const auto& read : record("app").reads) {
        names = names || (read.kind == jolt::engine::KeptRead::Kind::producer && read.what.starts_with(instance("gen") + "\n"));
    }
    EXPECT_TRUE(names);
}

TEST_F(InstanceFingerprintsTest, IDENT005_S10_AChangedInputOfAJobOfAnotherKindSendsItsReadersBackToLookups) {
    JOLT_SKIP_LINUX_WORKSPACE();
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    withGen();
    if (HasFatalFailure()) return;
    write("gen/gen.h.in", "#define GEN 1\n#define MORE 2\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The commands that ran: the compile of main.cpp, which waited for the
    // header, is a hit once it is there, as it doesn't include it.
    std::vector<std::string> ran;
    for (const auto& l : lines()) {
        if (l.starts_with("run ")) ran.push_back(l.substr(4));
    }
    ASSERT_EQ(ran.size(), 1u) << printed;
    EXPECT_TRUE(ran[0].starts_with(instance("gen") + " ")) << printed;
    EXPECT_GT(lookedUp("app", "main.cpp"), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "the job " + instance("gen") + " ")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "has another fingerprint")) << printed;
    // And the build after it uses the record that one kept.
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
    EXPECT_TRUE(uses("app")) << printed;
}

// Rule 4: with JOLT_CHECK_KEPT=1 a task instance whose record names a job
// of another kind is looked up, and its kept fingerprints are its jobs'.
TEST_F(InstanceFingerprintsTest, IDENT005_TheCheckPassesATaskInstanceThatReadsAJobOfAnotherKind) {
    JOLT_SKIP_LINUX_WORKSPACE();
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    withGen();
    if (HasFatalFailure()) return;
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"app"});
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    EXPECT_GT(lookedUp("app", "main.cpp"), 0u) << printed;
}

// Rule 2 (e), rule 10: another --salt is another value of an option the
// computation read.
TEST_F(InstanceFingerprintsTest, IDENT005_AnotherSaltUsesNoKeptFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    salt = "other";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "cxx.compile"), 3u) << printed;
    EXPECT_TRUE(usesNoneBecause("lib", "--salt")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "--salt")) << printed;
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    // And the build without it finds what it kept before.
    salt.reset();
    auto plain = run({"app"});
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    EXPECT_EQ(executed(plain, ""), 0u) << printed;
}

// Rule 2 (b): a changed flag is another kept evaluation, whose jobs have
// other fingerprints.
TEST_F(InstanceFingerprintsTest, IDENT005_AChangedFlagUsesNoKeptFingerprints) {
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
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_FALSE(uses("app")) << printed;
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again, ""), 0u) << printed;
    EXPECT_TRUE(uses("app")) << printed;
}

// Rule 2 (e): a variable of the task's env list that the jobs' fingerprints
// count is read from the client's environment.
TEST_F(InstanceFingerprintsTest, IDENT005_AChangedVariableUsesNoKeptFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", R"(task app {
  requires    = [lib]
  cxx.sources = ["main.cpp"]
  env         = ["APP_MODE"]
  use rule.cxx.executable
}
)");
    environment = std::vector<std::pair<std::string, std::string>>{{"APP_MODE", "one"}};
    for (const auto& kv : gopp::os::Environ()) {
        const std::string e = kv.str();
        const std::size_t eq = e.find('=');
        if (eq != std::string::npos && e.substr(0, eq) != "APP_MODE") environment->emplace_back(e.substr(0, eq), e.substr(eq + 1));
    }
    built();
    auto same = run({"app"});
    ASSERT_EQ(same.exit_code, 0) << errors(same) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    environment->front().second = "two";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(usesNoneBecause("app", "the variable APP_MODE changed")) << printed;
    EXPECT_EQ(executed(r, "main.cpp"), 1u) << printed;
}

// Rule 11: the records of at most 4 kept evaluations are kept for a task
// instance, the most recently used first.
TEST_F(InstanceFingerprintsTest, IDENT005_FourRecordsAreKeptTheMostRecentlyUsedFirst) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    const auto st = store();
    for (int k = 1; k <= 5; ++k) {
        write("app/jolt.build", "task app {\n  requires     = [lib]\n  cxx.sources  = [\"main.cpp\"]\n  cxx.cxxflags = [\"-DK=" + std::to_string(k) +
                                    "\"]\n  use rule.cxx.executable\n}\n");
        auto r = run({"app"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        auto all = jolt::engine::ReadInstanceFingerprints(st, instance("app"));
        ASSERT_TRUE(all.has_value());
        EXPECT_EQ(all->size(), static_cast<std::size_t>(std::min(k + 1, 4))) << k;
    }
    // The recipe of two builds ago: its record is the third, and then the
    // first.
    write("app/jolt.build", "task app {\n  requires     = [lib]\n  cxx.sources  = [\"main.cpp\"]\n  cxx.cxxflags = [\"-DK=3\"]\n  use rule.cxx.executable\n}\n");
    const auto before = *jolt::engine::ReadInstanceFingerprints(st, instance("app"));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_TRUE(uses("app")) << printed;
    const auto after = *jolt::engine::ReadInstanceFingerprints(st, instance("app"));
    ASSERT_EQ(after.size(), 4u);
    EXPECT_EQ(after[0].evaluation, before[2].evaluation);
    EXPECT_EQ(after[1].evaluation, before[0].evaluation);
}

// Rule 1: a task instance one of whose jobs failed has no kept fingerprints
// of that build.
TEST_F(InstanceFingerprintsTest, IDENT005_ATaskInstanceWithAFailedJobKeepsNone) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // Its link fails: lib's jobs all ran before it.
    write("app/main.cpp", "#include \"x.h\"\nint lib_missing();\nint main() { return lib_missing(); }\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("lib")))) << printed;
    EXPECT_FALSE(IsRegular(jolt::engine::InstanceFingerprintsFile(store(), instance("app")))) << printed;
}

// Rule 10: --evaluate uses no kept evaluation, and so no kept fingerprints;
// what it keeps is what the next build uses.
TEST_F(InstanceFingerprintsTest, IDENT005_EvaluateLooksItsJobsUp) {
    JOLT_SKIP_LINUX_WORKSPACE();
    built();
    evaluate = true;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    EXPECT_FALSE(uses("lib")) << printed;
    EXPECT_GT(lookedUp("lib", "a.cpp"), 0u) << printed;
    evaluate = false;
    auto after = run({"app"});
    ASSERT_EQ(after.exit_code, 0) << errors(after) << printed;
    EXPECT_TRUE(uses("lib")) << printed;
    EXPECT_TRUE(uses("app")) << printed;
}
