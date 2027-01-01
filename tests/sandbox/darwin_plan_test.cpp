// Tests of what the macOS sandbox decides (darwin_plan.hpp), on every OS.
// The denials are as macOS 15.7 logged them.
#include "sandbox/darwin_plan.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <variant>
#include <vector>

using namespace jolt::sandbox;

namespace {

// A file system in memory.
struct FakeFiles {
    std::map<std::string, std::string> links;
    std::set<std::string> files, dirs;
    mac::Files Get() const {
        mac::Files f;
        f.readlink = [this](const std::string& p) -> std::optional<std::string> {
            auto it = links.find(p);
            return it == links.end() ? std::nullopt : std::optional(it->second);
        };
        f.exists = [this](const std::string& p) {
            const std::string r = mac::Resolve(p, Get());
            return files.contains(r) || dirs.contains(r);
        };
        f.is_dir = [this](const std::string& p) { return dirs.contains(mac::Resolve(p, Get())); };
        return f;
    }
};

FakeFiles machine() {
    FakeFiles m;
    m.links = {{"/tmp", "private/tmp"}, {"/opt/homebrew/opt/x", "../Cellar/x/1.0"}, {"/opt/homebrew/bin/tool", "../opt/x/bin/tool"}, {"/loop", "/loop"}};
    m.files = {"/ws/in.txt", "/ws/secret.txt", "/ws/we\"ird\\.txt", "/opt/homebrew/Cellar/x/1.0/bin/tool", "/usr/bin/true", "/usr/bin/git", "/bin/ls", "/private/etc/ssl/cert.pem"};
    m.dirs = {"/ws", "/ws/dir", "/out", "/private/tmp", "/private/tmp/job", "/home", "/usr/local"};
    return m;
}

Spec spec() {
    Spec s;
    s.argv = {"tool"};
    s.env = {{"PATH", "/nowhere:/opt/homebrew/bin"}};
    s.mounts = {Mount{"/ws/in.txt"}, Mount{"/opt/homebrew/bin/tool"}, Mount{"/out", true}, Mount{"/missing"}};
    s.tmp = "/tmp/job";
    s.home = "/home";
    s.cwd = "/ws";
    s.watched = {"/ws"};
    return s;
}

mac::Access accessOf(const Spec& s, const FakeFiles& m) { return std::get<mac::Access>(mac::AccessOf(s, m.Get())); }

mac::Denial denial(std::string op, std::string target, std::string program = "t") { return {std::move(program), 7, std::move(op), std::move(target), "tag"}; }

bool has(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }

}  // namespace

TEST(DarwinPlan, SANDBOX001_APathIsResolvedAsTheKernelResolvesIt) {
    auto m = machine();
    std::vector<std::string> steps;
    EXPECT_EQ(mac::Resolve("/opt/homebrew/bin/tool", m.Get(), &steps), "/opt/homebrew/Cellar/x/1.0/bin/tool");
    // Both links on the way are passed, which the job's programs follow.
    for (const char* p : {"/", "/opt/homebrew/bin", "/opt/homebrew/bin/tool", "/opt/homebrew/opt", "/opt/homebrew/opt/x", "/opt/homebrew/Cellar/x/1.0/bin"}) {
        EXPECT_NE(std::find(steps.begin(), steps.end(), p), steps.end()) << p;
    }
    // ".." is the parent of what the link before it names.
    EXPECT_EQ(mac::Resolve("/tmp/../etc//./x", m.Get()), "/private/etc/x");
    EXPECT_EQ(mac::Resolve("/..", m.Get()), "/");
    (void)mac::Resolve("/loop/x", m.Get());  // ends
}

TEST(DarwinPlan, SANDBOX001_TheAccessIsTheMountsAndTheJobsOwnDirectories) {
    auto a = accessOf(spec(), machine());
    EXPECT_EQ(a.readable, (std::vector<std::string>{"/ws/in.txt", "/opt/homebrew/Cellar/x/1.0/bin/tool", "/out", "/private/tmp/job", "/home"}));
    EXPECT_EQ(a.writable, (std::vector<std::string>{"/out", "/private/tmp/job", "/home"}));
    EXPECT_TRUE(a.Reads("/out/x"));
    EXPECT_FALSE(a.Reads("/output"));
    EXPECT_FALSE(a.Reads("/ws/secret.txt"));
}

TEST(DarwinPlan, SANDBOX001_AJobThatRunsShRunsTheShellItStandsFor) {
    auto m = machine();
    m.files.insert({"/bin/sh", "/bin/bash"});
    m.links["/private/var/select/sh"] = "/bin/bash";
    auto s = spec();
    EXPECT_FALSE(accessOf(s, m).Reads("/bin/bash"));
    s.mounts.push_back(Mount{"/bin/sh"});
    EXPECT_TRUE(accessOf(s, m).Reads("/bin/bash"));
}

TEST(DarwinPlan, SANDBOX001_AMountAtAnotherPathIsAnError) {
    auto s = spec();
    s.mounts.push_back(Mount{"/ws/dir", false, "/jolt/src"});
    auto e = mac::AccessOf(s, machine().Get());
    ASSERT_TRUE(std::holds_alternative<std::string>(e));
    EXPECT_TRUE(has(std::get<std::string>(e), "/ws/dir can't be shown at /jolt/src"));
}

TEST(DarwinPlan, SANDBOX001_TheProfileDeniesAllButTheJobsPaths) {
    auto m = machine();
    auto s = spec();
    s.mounts.push_back(Mount{"/ws/we\"ird\\.txt"});
    const auto p = mac::Profile(s, accessOf(s, m), "jolt-1");
    EXPECT_TRUE(p.starts_with("(version 1)\n(deny ")) << p;
    EXPECT_TRUE(has(p, "(import \"system.sb\")\n(deny default (with message \"jolt-1\"))\n")) << p;
    EXPECT_TRUE(has(p, "(allow file-read* file-map-executable process-exec*\n  (subpath \"/ws/in.txt\")")) << p;
    EXPECT_TRUE(has(p, "(subpath \"/ws/we\\\"ird\\\\.txt\")")) << p;
    EXPECT_TRUE(has(p, "(allow file-write* file-ioctl network*\n  (subpath \"/out\")\n  (subpath \"/private/tmp/job\")\n  (subpath \"/home\"))")) << p;
    EXPECT_FALSE(has(p, "secret"));
    EXPECT_FALSE(has(p.substr(p.find("(deny default")), "(subpath \"/ws\")"));
    // The directories that hold a file it reads, one of them its working
    // directory, without which getcwd(3) fails; not one that holds a
    // directory it reads.
    EXPECT_TRUE(has(p, "(allow file-read-data\n  (literal \"/ws\")\n  (literal \"/opt/homebrew/Cellar/x/1.0/bin\"))")) << p;
    EXPECT_FALSE(has(p, "/missing"));
    // What Apple's OpenSSL library opens as it starts, and no more of its
    // directory (SANDBOX-002 rule 13).
    EXPECT_TRUE(has(p, "(literal \"/private/etc/ssl/openssl.cnf\")")) << p;
    EXPECT_FALSE(has(p, "/etc/ssl\"")) << p;
    // Every parenthesis outside a string is closed.
    int depth = 0;
    bool quoted = false;
    for (std::size_t k = 0; k < p.size(); ++k) {
        if (quoted && p[k] == '\\') {
            ++k;
        } else if (p[k] == '"') {
            quoted = !quoted;
        } else if (!quoted && (p[k] == '(' || p[k] == ')')) {
            depth += p[k] == '(' ? 1 : -1;
            ASSERT_GE(depth, 0);
        }
    }
    EXPECT_EQ(depth, 0);
}

TEST(DarwinPlan, SANDBOX011_WithoutAnAuditTheProfileIsTheSameAndLogsNothing) {
    auto s = spec();
    auto a = accessOf(s, machine());
    std::string with = mac::Profile(s, a, "x"), without = mac::Profile(s, a, "");
    EXPECT_TRUE(has(without, "(deny default (with no-log))"));
    for (std::size_t at; (at = with.find("(with message \"x\")")) != std::string::npos;) with.replace(at, 18, "(with no-log)");
    EXPECT_EQ(with, without);
}

TEST(DarwinPlan, SANDBOX004_OnlyWithNetworkIsMoreThanTheLoopbackReachable) {
    auto s = spec();
    auto a = accessOf(s, machine());
    const auto without = mac::Profile(s, a, "");
    EXPECT_TRUE(has(without, "(allow network-outbound (remote ip \"localhost:*\"))"));
    EXPECT_FALSE(has(without, "(allow network*)"));
    // A rule for any network operation with a filter on the local address
    // lets every connection out.
    EXPECT_FALSE(has(without, "(allow network* (local"));
    s.network = true;
    EXPECT_TRUE(has(mac::Profile(s, a, ""), "(allow network*)"));
    // And with it name resolution's and TLS' files, and the links to them.
    auto m = machine();
    m.links["/etc"] = "private/etc";
    m.dirs.insert("/private/etc/ssl");
    a = accessOf(s, m);
    EXPECT_TRUE(a.Reads("/private/etc/ssl/cert.pem"));
    EXPECT_NE(std::find(a.passed.begin(), a.passed.end(), "/etc"), a.passed.end());
}

TEST(DarwinPlan, SANDBOX001_ADenialIsReadFromItsLogMessage) {
    auto d = mac::ParseDenial("Sandbox: t(1259) deny(1) file-write-create /private/tmp/jolt-spike-x\nT-files");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->program, "t");
    EXPECT_EQ(d->pid, 1259);
    EXPECT_EQ(d->operation, "file-write-create");
    EXPECT_EQ(d->target, "/private/tmp/jolt-spike-x");
    EXPECT_EQ(d->tag, "T-files");
    d = mac::ParseDenial("2 duplicate reports for Sandbox: my (odd) prog(12) deny(1) file-read-data /a b\nc\ntag");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->program, "my (odd) prog");
    EXPECT_EQ(d->target, "/a b\nc");
    EXPECT_EQ(d->tag, "tag");
    d = mac::ParseDenial("Sandbox: init(1280) deny(1) forbidden-sandbox-reinit");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->operation, "forbidden-sandbox-reinit");
    EXPECT_EQ(d->target, "");
    EXPECT_EQ(d->tag, "");
    EXPECT_FALSE(mac::ParseDenial("Sandbox apply: init[1229] <bytes>"));
    EXPECT_FALSE(mac::ParseDenial("Sandbox: "));
    EXPECT_FALSE(mac::ParseDenial(""));
}

TEST(DarwinPlan, SANDBOX001_S13_AccessesThatExistBelowTheWorkspaceAreViolations) {
    auto m = machine();
    auto s = spec();
    auto v = mac::Violations({denial("file-read-data", "/ws/secret.txt"), denial("file-read-metadata", "/ws/secret.txt"), denial("file-read-data", "/ws/dir"),
                              denial("file-read-data", "/ws/nope"), denial("file-read-data", "/private/etc/ssl/cert.pem"), denial("file-read-data", "/dev/tty"),
                              denial("file-write-data", "/dev/tty"), denial("mach-lookup", "com.apple.x"), denial("sysctl-read", "kern.bootargs")},
                             s, accessOf(s, m), m.Get());
    EXPECT_EQ(v, (std::vector<Violation>{{"read", "/ws/secret.txt"}, {"list", "/ws/dir"}}));
}

TEST(DarwinPlan, SANDBOX001_S34_TheFrameworksTextEncodingSettingsArentReported) {
    auto m = machine();
    m.dirs.insert("/Users/me");
    for (const char* f : {"/Users/me/.CFUserTextEncoding", "/Users/me/sub/.CFUserTextEncoding", "/Users/me/.profile"}) m.files.insert(f);
    auto s = spec();
    s.watched.push_back("/Users/me");
    const auto a = accessOf(s, m);
    auto v = mac::Violations({denial("file-read-data", "/Users/me/.CFUserTextEncoding"), denial("file-read-data", "/Users/me/.profile"),
                              denial("file-read-data", "/Users/me/sub/.CFUserTextEncoding"), denial("file-write-data", "/Users/me/.CFUserTextEncoding")},
                             s, a, m.Get());
    EXPECT_EQ(v, (std::vector<Violation>{{"read", "/Users/me/.profile"}, {"read", "/Users/me/sub/.CFUserTextEncoding"}, {"write", "/Users/me/.CFUserTextEncoding"}}));
    EXPECT_TRUE(has(mac::Profile(s, a, "x"), "(literal \"/Users/me/.CFUserTextEncoding\")"));
}

TEST(DarwinPlan, SANDBOX002_S10_WritingOutsideTheJobsDirectoriesIsAViolationAnywhere) {
    auto m = machine();
    auto s = spec();
    auto v = mac::Violations({denial("file-write-create", "/private/tmp/scratch"), denial("file-write-unlink", "/ws/secret.txt"), denial("file-write-data", "/ws/in.txt")},
                             s, accessOf(s, m), m.Get());
    EXPECT_EQ(v, (std::vector<Violation>{{"write", "/private/tmp/scratch"}, {"write", "/ws/secret.txt"}, {"write", "/ws/in.txt"}}));
}

TEST(DarwinPlan, SANDBOX001_RunningAProgramIsAViolationUnlessThePathSearchFindsAnother) {
#if defined(_WIN32)
    GTEST_SKIP() << "PATH is separated by ';' on Windows";
#endif
    auto m = machine();
    m.files.insert("/usr/bin/tool");
    auto s = spec();
    auto v = mac::Violations({denial("process-exec*", "/usr/bin/true"), denial("process-exec*", "/usr/bin/tool"), denial("process-exec*", "/usr/bin/nope")}, s,
                             accessOf(s, m), m.Get());
    EXPECT_EQ(v, (std::vector<Violation>{{"execute", "/usr/bin/true"}}));
}

TEST(DarwinPlan, SANDBOX001_S31_AConnectionIsNamedByItsPortAndProgram) {
    auto m = machine();
    auto s = spec();
    auto v = mac::Violations({denial("network-outbound", "remote:*:443", "nc"), denial("network-outbound", "remote:*:443", "nc"),
                              denial("system-socket", "domain:32 type:2 protocol:2", "nc")},
                             s, accessOf(s, m), m.Get());
    ASSERT_EQ(v, (std::vector<Violation>{{"connect", "port 443 (nc)"}}));
    EXPECT_EQ(ViolationsText(v), "the sandbox forbids what it tried: connect to port 443 (nc)");
}

TEST(DarwinPlan, SANDBOX001_ALookupIsNamedByItsProgram) {
    auto m = machine();
    auto s = spec();
    auto v = mac::Violations({denial("network-outbound", "/private/var/run/mDNSResponder", "curl")}, s, accessOf(s, m), m.Get());
    EXPECT_EQ(ViolationsText(v), "the sandbox forbids what it tried: look up a host name (curl)");
}

// ---- what macOS' log lacks (SANDBOX-011): the first eight denials of each
// minute.

namespace {

constexpr std::int64_t ms = 1'000'000, second = 1000 * ms;
using Answer = mac::LogGaps::Answer;

// Pumps on a machine whose log lacks what it lacks on macOS.
struct FakeLog {
    mac::LogGaps gaps{"own"};
    std::int64_t minute = -1;
    int unlogged = 0;
    std::map<std::string, long> seq;
    bool logsAll = false;
    // How long macOS takes to leave one out, while it logs the others.
    std::int64_t busy = 0, free = 0;
    // Whether a denial made at t is logged.
    bool Denied(std::int64_t t) {
        if (logsAll) return true;
        if (minute < 0 || t >= minute + 60 * second) minute = t, unlogged = 0;
        if (unlogged >= 8 || t < free) return true;
        ++unlogged, free = t + busy;
        return false;
    }
    void Pump(std::int64_t from, std::int64_t to, std::int64_t every, const std::string& id = "own") {
        for (auto t = from; t < to; t += every) One(t, id);
    }
    void One(std::int64_t t, const std::string& id = "own") {
        const long n = seq[id]++;
        if (Denied(t)) gaps.See({id, n, t});
    }
};

}  // namespace

TEST(DarwinPlan, SANDBOX011_WhatIsntAViolationIsntLogged) {
    const auto m = machine();
    Spec s = spec();
    s.watched = {"/ws", "relative"};
    const auto a = accessOf(s, m);
    const auto with = mac::Profile(s, a, "x");
    const auto quiet = with.find("(with no-report)"), watched = with.find("(deny file-read* file-map-executable (with message \"x\")\n  (subpath \"/ws\"))"),
               system = with.find("(import \"system.sb\")");
    ASSERT_NE(quiet, std::string::npos) << with;
    ASSERT_NE(watched, std::string::npos) << with;
    // The last rule that matches counts.
    EXPECT_LT(quiet, watched);
    EXPECT_LT(watched, system);
}

TEST(DarwinPlan, APumpsPathSaysWhichItIs) {
    auto e = mac::ParsePumpPath(mac::PumpPath({"12x3f", 7, 123456789}));
    ASSERT_TRUE(e);
    EXPECT_EQ(e->id, "12x3f");
    EXPECT_EQ(e->seq, 7);
    EXPECT_EQ(e->time, 123456789);
    for (const char* p : {"/private/tmp/x", "/private/tmp/jolt-pump-", "/private/tmp/jolt-pump-a-1", "/private/tmp/jolt-pump-a-1-2x", "/private/tmp/jolt-pump--1-2"}) {
        EXPECT_FALSE(mac::ParsePumpPath(p)) << p;
    }
}

TEST(DarwinPlan, SANDBOX011_AMinuteWhoseEightWereThePumpsLosesNothingElse) {
    FakeLog l;
    l.Denied(0);  // a minute is under way
    l.Pump(10 * second, 60 * second + 200 * ms, 5 * ms);
    ASSERT_TRUE(l.gaps.Started());
    EXPECT_GE(*l.gaps.Started(), 60 * second - 5 * ms);
    EXPECT_LE(*l.gaps.Started(), 60 * second);
    EXPECT_EQ(l.gaps.Between(10 * second, 60 * second + 100 * ms), Answer::Complete);
    // Until the next minute, whose start is to be seen first.
    EXPECT_EQ(l.gaps.Between(61 * second, 119 * second), Answer::Complete);
    EXPECT_EQ(l.gaps.Between(61 * second, 121 * second), Answer::Pending);
    l.Pump(120 * second - 10 * ms, 120 * second + 100 * ms, ms);
    EXPECT_EQ(l.gaps.Between(61 * second, 121 * second), Answer::Complete);
}

// As macOS 15 does it: one at a time, and the pump goes on until all eight
// are missing.
TEST(DarwinPlan, SANDBOX011_TheEightAreLeftOutOneAtATime) {
    FakeLog l;
    l.gaps.Known(0);
    l.minute = 0, l.unlogged = 8, l.busy = 12 * ms;
    l.One(59 * second);
    auto t = 60 * second;
    for (; !l.gaps.Settled() || *l.gaps.Started() == 0; t += ms / 2) {
        ASSERT_LT(t, 61 * second);
        if (l.unlogged > 1 && l.unlogged < 8 && l.gaps.Started() != 0) {
            EXPECT_FALSE(l.gaps.Settled());
        }
        l.One(t);
    }
    EXPECT_EQ(l.unlogged, 8);
    EXPECT_GT(t, 60 * second + 7 * 12 * ms);
    EXPECT_EQ(l.gaps.Between(10 * second, 60 * second + 50 * ms), Answer::Complete);
    EXPECT_EQ(l.gaps.Between(61 * second, 63 * second), Answer::Complete);
}

// A pump that sleeps until a minute's end is woken when the next one starts
// before: what it knows of the last one's start was late.
TEST(DarwinPlan, SANDBOX011_AMinuteThatStartsEarlyWakesThePump) {
    FakeLog l;
    l.gaps.Known(3 * second);
    l.minute = 0, l.unlogged = 8, l.busy = 12 * ms;
    l.Pump(58 * second, 58 * second + 5 * ms, ms);
    EXPECT_EQ(l.gaps.ForPump(), 3 * second);
    // The ten made when a job has ended, one of which is missing.
    l.Pump(61 * second, 61 * second + ms, ms / 10);
    EXPECT_EQ(l.unlogged, 1);
    EXPECT_EQ(l.gaps.ForPump(), 0);
    EXPECT_EQ(l.gaps.Between(59 * second, 61 * second), Answer::Pending);
    l.Pump(61 * second + 2 * ms, 61 * second + 200 * ms, ms);
    EXPECT_EQ(l.unlogged, 8);
    EXPECT_EQ(l.gaps.Between(59 * second, 61 * second), Answer::Complete);
    EXPECT_NE(l.gaps.ForPump(), 0);
    EXPECT_LE(l.gaps.ForPump(), 61 * second);
}

TEST(DarwinPlan, SANDBOX011_ThePumpGoesOnForAWhileIfOthersWereAmongTheEight) {
    FakeLog l;
    l.gaps.Known(0);
    l.minute = 0, l.unlogged = 8, l.busy = 12 * ms;
    l.One(59 * second);
    EXPECT_FALSE(l.Denied(60 * second));  // a job's
    l.Pump(60 * second + 13 * ms, 62 * second + 900 * ms, ms);
    EXPECT_FALSE(l.gaps.Settled());
    EXPECT_EQ(l.gaps.Between(10 * second, 60 * second + 20 * ms), Answer::Pending);
    l.Pump(62 * second + 900 * ms, 63 * second + 200 * ms, ms);
    EXPECT_TRUE(l.gaps.Settled());
    EXPECT_EQ(l.gaps.Between(10 * second, 60 * second + 20 * ms), Answer::Incomplete);
    EXPECT_EQ(l.gaps.Between(62 * second, 63 * second), Answer::Complete);
}

// As when builds follow each other: more than a second between two of them.
TEST(DarwinPlan, SANDBOX011_TheEightMayTakeSeconds) {
    FakeLog l;
    l.gaps.Known(0);
    l.minute = 0, l.unlogged = 8, l.busy = 1300 * ms;
    l.One(59 * second);
    l.Pump(60 * second, 62 * second, 5 * ms);
    EXPECT_EQ(l.gaps.ForPump(), 0);
    EXPECT_EQ(l.gaps.Between(50 * second, 61 * second), Answer::Pending);
    l.Pump(62 * second, 70 * second, 5 * ms);
    EXPECT_EQ(l.unlogged, 8);
    EXPECT_EQ(l.gaps.Between(50 * second, 61 * second), Answer::Complete);
    EXPECT_NE(l.gaps.ForPump(), 0);
}

TEST(DarwinPlan, SANDBOX011_AnotherDenialAmongTheEightMakesTheLogIncomplete) {
    FakeLog l;
    l.gaps.Known(0);
    l.minute = 0, l.unlogged = 8;
    l.One(59 * second);
    EXPECT_FALSE(l.Denied(60 * second));  // a job's
    l.Pump(60 * second + ms, 60 * second + 50 * ms, ms);
    EXPECT_EQ(l.gaps.Between(10 * second, 60 * second + 20 * ms), Answer::Pending);
    l.One(64 * second);
    EXPECT_EQ(l.gaps.Between(10 * second, 60 * second + 20 * ms), Answer::Incomplete);
    // Not for a job that ended before, or started after.
    EXPECT_EQ(l.gaps.Between(10 * second, 50 * second), Answer::Complete);
    EXPECT_EQ(l.gaps.Between(61 * second, 64 * second), Answer::Complete);
}

TEST(DarwinPlan, SANDBOX011_TheEightOfTwoBuildsPumpsCountTogether) {
    FakeLog l;
    l.gaps.Known(0);
    l.minute = 0, l.unlogged = 8;
    l.One(59 * second);
    l.One(59 * second, "other");
    for (int k = 0; k < 20; ++k) {
        l.One(60 * second + 2 * k * ms);
        l.One(60 * second + (2 * k + 1) * ms, "other");
    }
    EXPECT_EQ(l.gaps.Between(10 * second, 61 * second), Answer::Complete);
}

TEST(DarwinPlan, SANDBOX011_EightOfOthersAreNoticed) {
    FakeLog l;
    l.gaps.Known(0);
    l.minute = 0, l.unlogged = 8;
    for (int k = 0; k < 8; ++k) EXPECT_FALSE(l.Denied(60 * second + k));
    l.Pump(60 * second + ms, 63 * second, 5 * ms);
    EXPECT_FALSE(l.gaps.Started());
    EXPECT_EQ(l.gaps.Between(10 * second, 61 * second), Answer::Incomplete);
    EXPECT_EQ(l.gaps.Between(10 * second, 59 * second), Answer::Complete);
    // The one after is found again.
    l.Pump(63 * second, 121 * second, 5 * ms);
    EXPECT_TRUE(l.gaps.Started());
    EXPECT_EQ(l.gaps.Between(70 * second, 121 * second), Answer::Complete);
}

TEST(DarwinPlan, SANDBOX011_AMacOSThatLogsEveryDenialIsNoticed) {
    FakeLog l;
    l.logsAll = true;
    l.Pump(0, 61 * second, 5 * ms);
    EXPECT_FALSE(l.gaps.LogsAll());
    l.Pump(61 * second, 63 * second, 5 * ms);
    EXPECT_TRUE(l.gaps.LogsAll());
    EXPECT_EQ(l.gaps.Between(0, 500 * second), Answer::Complete);
}
