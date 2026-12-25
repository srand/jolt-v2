// End-to-end tests of audits (SANDBOX-011): a build checks its jobs for
// sandbox violations only when it is asked to, with --audit or with
// audit = true in the workspace block (DSL-011 rule 12). Without, what a job
// reaches for fails for it all the same, and isn't reported.
#include "cli/main.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background's job: it declares the input in.txt and the output
// out.txt, and its command reads secret.txt, which it doesn't declare,
// ignores the error, says what it saw and writes it to out.txt. `caps` is a
// line of the rule's body, and `more` more commands of its script, whose
// output goes after what it saw; $0 is the test program.
std::string peekRule(const std::string& name, const std::string& caps = "", const std::string& more = "") {
    return "rule " + name + " {\n  param src: path\n  use host.sh\n  use host.jolttest\n" + caps +
           "  job {\n    inputs  = [src]\n    outputs = [\"out.txt\"]\n"
           "    run     = [\"${host.sh}\", \"-c\", \"r=$({ \\\"$0\\\" __jolt-test try-read secret.txt; " + more +
           "} 2>&1); echo \\\"$r\\\"; echo \\\"$r\\\" > ${out}/out.txt; exit 0\", \"${host.jolttest}\"]\n  }\n"
           "  export out { files = outputs(\".txt\") }\n}\n";
}

class AuditTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    bool auditByDefault = false;
    const std::string job = "gen@linux-amd64-gcc job out.txt";

    void SetUp() override {
        // As jolt runs: a build audits only when it is asked to. The test
        // program's builds audit otherwise (tests/main.cpp).
        auditByDefault = AuditByDefault();
        SetAuditByDefault(false);
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        HelperOnPath();
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "audit-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        workspace("");
        write("rules/hosts.rules", "host sh\nhost jolttest\n");
        write("rules/peek.rules", peekRule("peek"));
        write("gen/jolt.build", "task gen {\n  use rule.peek { src = \"in.txt\" }\n}\n");
        write("gen/in.txt", "a\n");
        write("gen/secret.txt", "secret\n");
    }
    void TearDown() override {
        SetAuditByDefault(auditByDefault);
        if (!base.empty()) RemoveAll(base);
    }

    // jolt.workspace, with the given lines in its workspace block.
    void workspace(const std::string& lines) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n" + lines +
                                    "}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    // jolt build <requests>: with --audit (true), --no-audit (false) or
    // neither, and with --force.
    SessionResult run(std::vector<std::string> requests, std::optional<bool> audit = std::nullopt, bool force = false) {
        printed.clear();
        SessionOptions o;
        // No stage line, however loaded the machine is (ENGINE-006).
        o.stage_after = std::chrono::hours(1);
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.audit = audit;
        o.force = force;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    // jolt <args> in the workspace, with $XDG_CACHE_HOME under the test's
    // directory; what it printed on stderr goes to `printed`.
    int cli(std::vector<std::string> args) {
        auto [saved, had] = gopp::os::LookupEnv("XDG_CACHE_HOME");
        gopp::os::Setenv("XDG_CACHE_HOME", Join(base, "xdg-cache"));
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        if (had) gopp::os::Setenv("XDG_CACHE_HOME", saved);
        else gopp::os::Unsetenv("XDG_CACHE_HOME");
        printed = out.String().str() + err.String().str();
        return code;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string artifact() const { return Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt"); }
    std::string secret() const { return Join(ws, "gen/secret.txt"); }
    // What the command saw of secret.txt: that it doesn't exist.
    static bool sawNoSecret(const std::string& text) {
        return text.find(std::string("error: ")) != std::string::npos && text.find(std::strerror(ENOENT)) != std::string::npos;
    }
    static bool reported(const std::string& text) { return text.find("the sandbox forbids") != std::string::npos; }
};

}  // namespace

TEST_F(AuditTest, SANDBOX011_S01_ABuildThatDoesntAuditDoesntReportWhatAJobReachesFor) {
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded " + job + " ("), std::string::npos) << printed;
    ASSERT_TRUE(Exists(artifact()));
    EXPECT_TRUE(sawNoSecret(ReadFile(artifact()))) << ReadFile(artifact());
    EXPECT_FALSE(reported(errors(r) + printed)) << errors(r) << printed;
    EXPECT_EQ((errors(r) + printed).find(secret()), std::string::npos) << errors(r) << printed;
}

TEST_F(AuditTest, SANDBOX011_S02_ABuildThatAuditsFailsTheJobAndNamesWhatItReachedFor) {
    auto r = run({"gen"}, true);
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find(job + ": the sandbox forbids what it tried: read " + secret()), std::string::npos) << e;
    // The command saw no file all the same, as its output says.
    EXPECT_TRUE(sawNoSecret(e + printed)) << e << printed;
    // No artifact (SANDBOX-001 rule 13): the next audit runs the job again.
    EXPECT_FALSE(Exists(artifact()));
    r = run({"gen"}, true);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(printed.find("failed " + job + " ("), std::string::npos) << printed;
}

// --audit and --no-audit as the command line takes them, on jolt build and
// on jolt monitor (rule 1).
TEST_F(AuditTest, SANDBOX011_S02_S04_TheCommandLinesAuditAndNoAudit) {
    EXPECT_EQ(cli({"build", "--audit", "gen"}), 1) << printed;
    EXPECT_NE(printed.find("the sandbox forbids what it tried: read " + secret()), std::string::npos) << printed;
    EXPECT_FALSE(Exists(artifact()));
    // The workspace asks for an audit, and --no-audit turns it off.
    workspace("  audit          = true\n");
    EXPECT_EQ(cli({"build", "gen"}), 1) << printed;
    EXPECT_NE(printed.find("read " + secret()), std::string::npos) << printed;
    EXPECT_EQ(cli({"build", "--no-audit", "gen"}), 0) << printed;
    EXPECT_FALSE(reported(printed)) << printed;
    EXPECT_TRUE(Exists(artifact()));
}

TEST_F(AuditTest, SANDBOX011_S03_AWorkspaceCanMakeItsBuildsAudit) {
    workspace("  audit          = true\n");
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find(job + ": the sandbox forbids what it tried: read " + secret()), std::string::npos) << errors(r);
    // audit = false is what a workspace without the setting has.
    workspace("  audit          = false\n");
    r = run({"gen"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(reported(errors(r) + printed)) << errors(r) << printed;
}

TEST_F(AuditTest, SANDBOX011_S04_NoAuditTurnsOffTheAuditAWorkspaceAsksFor) {
    workspace("  audit          = true\n");
    auto r = run({"gen"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded " + job + " ("), std::string::npos) << printed;
    EXPECT_FALSE(reported(errors(r) + printed)) << errors(r) << printed;
    // And --audit audits where the workspace says audit = false.
    workspace("  audit          = false\n");
    r = run({"gen"}, true, true);
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find("read " + secret()), std::string::npos) << errors(r);
}

TEST_F(AuditTest, SANDBOX011_S05_AuditAndNoAuditTogetherAreAUsageError) {
    for (const char* command : {"build", "monitor"}) {
        EXPECT_EQ(cli({command, "--audit", "--no-audit", "gen"}), 2) << command << ": " << printed;
        EXPECT_NE(printed.find("--audit"), std::string::npos) << printed;
        EXPECT_NE(printed.find("--no-audit"), std::string::npos) << printed;
        // No job ran.
        EXPECT_EQ(printed.find(job), std::string::npos) << printed;
        EXPECT_FALSE(Exists(artifact()));
    }
}

TEST_F(AuditTest, SANDBOX011_S06_WithoutAnAuditAJobIsConfinedAllTheSame) {
    auto git = OnPath("git");
    if (!git) GTEST_SKIP() << "no git on PATH";
    write("rules/peek.rules", peekRule("peek", "",
                                       "\\\"$0\\\" __jolt-test write generated.h x || echo write-refused; "
                                       "\\\"$0\\\" __jolt-test connect 93.184.216.34 443 || echo connect-failed; "
                                       "\\\"$0\\\" __jolt-test try-exec " + *git + " --version; "));
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded " + job + " ("), std::string::npos) << printed;
    EXPECT_FALSE(reported(errors(r) + printed)) << errors(r) << printed;
    ASSERT_TRUE(Exists(artifact()));
    const std::string saw = ReadFile(artifact());
    // Its first line is the read of secret.txt, its last the execution of
    // git: neither happened.
    EXPECT_TRUE(saw.starts_with("error: ")) << saw;
    EXPECT_EQ(saw.find("read\n"), std::string::npos) << saw;
    EXPECT_NE(saw.find("write-refused"), std::string::npos) << saw;
    EXPECT_FALSE(Exists(Join(ws, "gen/generated.h")));
    EXPECT_NE(saw.find("connect-failed"), std::string::npos) << saw;
    EXPECT_EQ(saw.find("connected"), std::string::npos) << saw;
    EXPECT_EQ(saw.find("ran\n"), std::string::npos) << saw;
    EXPECT_NE(saw.rfind("error: "), 0u) << "git didn't run: " << saw;
    // The same job in an audit fails, naming each of them.
    r = run({"gen"}, true, true);
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("read " + secret()), std::string::npos) << e;
    EXPECT_NE(e.find("write " + Join(ws, "gen/generated.h")), std::string::npos) << e;
    EXPECT_NE(e.find("connect to 93.184.216.34:443"), std::string::npos) << e;
    EXPECT_NE(e.find("execute " + *git), std::string::npos) << e;
}

TEST_F(AuditTest, SANDBOX011_S07_AnAuditUsesTheArtifactsOfBuildsThatDidntAudit) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed;
    // The audit finds the job's artifact, under the same fingerprint: the
    // job doesn't run, so nothing of it is checked.
    auto r = run({"gen"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(WithoutClientWork(printed), "") << "a cache hit prints nothing (ENGINE-006)";
    // And the other way round: nothing runs in a build that doesn't audit
    // after it either.
    r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(WithoutClientWork(printed), "");
    // --audit --force runs it, and it fails.
    r = run({"gen"}, true, true);
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find(job + ": the sandbox forbids what it tried: read " + secret()), std::string::npos) << errors(r);
}

TEST_F(AuditTest, SANDBOX011_S09_AJobWithCapsSandboxIsntCheckedInAnAuditEither) {
    write("rules/peek.rules", peekRule("peek", "  use caps.sandbox\n"));
    auto r = run({"gen"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(Exists(artifact()));
    EXPECT_TRUE(sawNoSecret(ReadFile(artifact()))) << ReadFile(artifact());
    EXPECT_FALSE(reported(errors(r) + printed)) << errors(r) << printed;
}

TEST_F(AuditTest, SANDBOX011_S10_AuditTakesABoolean) {
    workspace("  audit          = \"yes\"\n");
    auto r = run({"gen"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("jolt.workspace:4:20: audit = \"yes\""), std::string::npos) << e;
    EXPECT_NE(e.find("true or false"), std::string::npos) << e;
    EXPECT_EQ(printed.find(job), std::string::npos) << printed;
    EXPECT_FALSE(Exists(artifact()));
}

// Only the workspace root's audit counts (DSL-011 rule 12): an included
// workspace's is read, and ignored.
TEST_F(AuditTest, DSL011_Rule12_AnIncludedWorkspacesAuditIsIgnored) {
    workspace("  include        = [\"third_party/sub\"]\n");
    write("third_party/sub/jolt.workspace", "workspace {\n  rules = \"rules\"\n  audit = true\n}\n");
    write("third_party/sub/rules/.keep", "");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(reported(errors(r) + printed)) << errors(r) << printed;
    // Its value is checked all the same.
    write("third_party/sub/jolt.workspace", "workspace {\n  rules = \"rules\"\n  audit = 1\n}\n");
    r = run({"gen"}, std::nullopt, true);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("audit = 1"), std::string::npos) << errors(r);
}
