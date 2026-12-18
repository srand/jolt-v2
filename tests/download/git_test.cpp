// Unit tests of the primitive git (DOWNLOAD-002): its field checks, its
// fingerprint's fields, submodule URLs and paths, sparse patterns, and the
// isolated configuration and environment git runs with.
#include "download/git.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>

using namespace jolt;
using dsl::Value;

namespace {

const std::string rev40 = "3f7a9c2e4b1d8a6f0c5e9b2d7a4f1c8e6b3d0a95";

cxx::FieldValues valid() {
    return {{"url", Value::String("https://git.example/rapidyaml.git")}, {"rev", Value::String(rev40)}};
}

std::string errorOf(const cxx::FieldValues& f) {
    auto r = git::Check(f, "ryml_src", [](const std::string& field) { return "git." + field; });
    if (auto* e = std::get_if<git::FieldError>(&r)) return e->field + ": " + e->message;
    return {};
}

std::string with(const std::vector<std::pair<std::string, std::string>>& env, const std::string& name) {
    for (const auto& [k, v] : env) {
        if (k == name) return v;
    }
    return "<unset>";
}

}  // namespace

TEST(DOWNLOAD002, TheDefaults) {
    auto r = git::Check(valid(), "ryml_src");
    ASSERT_TRUE(std::holds_alternative<git::Job>(r));
    const auto& j = std::get<git::Job>(r);
    EXPECT_EQ(j.url, "https://git.example/rapidyaml.git");
    EXPECT_EQ(j.rev, rev40);
    EXPECT_FALSE(j.submodules);
    EXPECT_EQ(j.depth, 1);
    EXPECT_EQ(j.reference, "");
    EXPECT_FALSE(j.lfs);
    EXPECT_TRUE(j.sparse.empty());
    EXPECT_EQ(git::Outputs(j), (std::vector<std::string>{"tree/"}));
}

TEST(DOWNLOAD002, ASha256CommitIdIsARev) {
    auto f = valid();
    f["rev"] = Value::String(std::string(64, 'a'));
    EXPECT_EQ(errorOf(f), "");
}

TEST(DOWNLOAD002, ARevThatIsntAFullLowerCaseCommitIdIsAnError) {
    for (const std::string& rev : {std::string("main"), std::string("v1.0"), rev40.substr(0, 12), std::string("3F7A9C2E4B1D8A6F0C5E9B2D7A4F1C8E6B3D0A95"),
                                   rev40 + "0", std::string(""), std::string(39, 'a') + "g"}) {
        auto f = valid();
        f["rev"] = Value::String(rev);
        std::string e = errorOf(f);
        EXPECT_TRUE(e.starts_with("rev: ")) << rev << ": " << e;
        EXPECT_NE(e.find("\"ryml_src\""), std::string::npos) << e;
        EXPECT_NE(e.find("git.rev \"" + rev + "\""), std::string::npos) << e;
    }
}

TEST(DOWNLOAD002, AUrlThatIsntHttpsIsAnError) {
    // ssh URLs are accepted since DOWNLOAD-003 rule 3; the job fails on a
    // machine without an ssh entry for the host.
    for (std::string u : {"http://git.example/r.git", "ssh://ci:pw@git.example/r.git", "file:///srv/r.git", "/srv/r.git", "C:/srv/r.git",
                                 "https://", "https:///r.git", "git://git.example/r.git", "https://git.example/r .git"}) {
        auto f = valid();
        f["url"] = Value::String(u);
        std::string e = errorOf(f);
        EXPECT_TRUE(e.starts_with("url: ")) << u << ": " << e;
    }
    for (std::string u : {"https://git.example/r.git", "HTTPS://git.example/r.git", "https://127.0.0.1:8443/r.git", "https://[::1]:8443/r",
                          "git@git.example:r.git", "ssh://git.example/r.git", "ssh://git@git.example:2222/team/r.git"}) {
        auto f = valid();
        f["url"] = Value::String(u);
        EXPECT_EQ(errorOf(f), "") << u;
    }
}

// Security: jobs receive no credentials (principles.md, No secrets in jobs).
TEST(DOWNLOAD002, AUrlWithAUserNameOrPasswordIsAnErrorThatHidesThem) {
    for (std::string u : {"https://ci:s3cret@git.example/r.git", "https://s3cret@git.example/r.git", "https://ci:s3cret@git.example"}) {
        auto f = valid();
        f["url"] = Value::String(u);
        std::string e = errorOf(f);
        EXPECT_TRUE(e.starts_with("url: ")) << e;
        EXPECT_NE(e.find("user name or password"), std::string::npos) << e;
        EXPECT_EQ(e.find("s3cret"), std::string::npos) << e;
    }
    EXPECT_EQ(git::Redacted("https://ci:s3cret@git.example/a@b"), "https://***@git.example/a@b");
    EXPECT_EQ(git::Redacted("https://git.example/a@b"), "https://git.example/a@b");
    EXPECT_EQ(git::Redacted("git@git.example:c4core.git"), "git@git.example:c4core.git");
}

TEST(DOWNLOAD002, ANegativeDepthIsAnError) {
    auto f = valid();
    f["depth"] = Value::Int(-1);
    std::string e = errorOf(f);
    EXPECT_TRUE(e.starts_with("depth: ")) << e;
    EXPECT_NE(e.find("git.depth"), std::string::npos) << e;
    f["depth"] = Value::Int(0);
    EXPECT_EQ(errorOf(f), "");
}

TEST(DOWNLOAD002, ASparseEntryThatIsEmptyAbsoluteOrClimbsIsAnError) {
    for (std::string s : {"", "/src", "\\src", "C:/src", "..", "../src", "src/../..", "a/../b"}) {
        auto f = valid();
        f["sparse"] = Value::List({Value::String("ext"), Value::String(s)});
        std::string e = errorOf(f);
        EXPECT_TRUE(e.starts_with("sparse: ")) << s << ": " << e;
        EXPECT_NE(e.find("\"" + s + "\""), std::string::npos) << e;
    }
    auto f = valid();
    f["sparse"] = Value::List({Value::String("src"), Value::String("ext/c4core/"), Value::String("a..b")});
    EXPECT_EQ(errorOf(f), "");
}

// The fingerprint covers url, rev, submodules, lfs and sparse, but not
// depth or reference.
TEST(DOWNLOAD002, InfluencesLeaveOutDepthAndReference) {
    git::Job j;
    j.url = "https://git.example/rapidyaml.git";
    j.rev = rev40;
    auto base = git::Influences(j);
    git::Job other = j;
    other.depth = 0;
    other.reference = "/srv/mirrors/rapidyaml.git";
    EXPECT_EQ(git::Influences(other), base);
    for (auto change : std::vector<std::function<void(git::Job&)>>{[](git::Job& x) { x.url += "x"; }, [](git::Job& x) { x.rev[0] = '0'; },
                                                                    [](git::Job& x) { x.submodules = true; }, [](git::Job& x) { x.lfs = true; },
                                                                    [](git::Job& x) { x.sparse = {"src"}; }}) {
        git::Job c = j;
        change(c);
        EXPECT_NE(git::Influences(c), base);
    }
}

TEST(DOWNLOAD002, RelativeSubmoduleUrlsResolveAgainstTheUrl) {
    auto ok = [](const std::string& base, const std::string& u) {
        auto r = git::SubmoduleUrl(base, u);
        return r.index() == 0 ? std::get<0>(r) : "error: " + std::get<1>(r);
    };
    EXPECT_EQ(ok("https://git.example/biojppm/rapidyaml.git", "../c4core.git"), "https://git.example/biojppm/c4core.git");
    EXPECT_EQ(ok("https://git.example/biojppm/rapidyaml.git/", "../c4core.git"), "https://git.example/biojppm/c4core.git");
    EXPECT_EQ(ok("https://git.example/biojppm/rapidyaml.git", "../../other/c4core"), "https://git.example/other/c4core");
    EXPECT_EQ(ok("https://git.example/biojppm/rapidyaml.git", "./sub"), "https://git.example/biojppm/rapidyaml.git/sub");
    EXPECT_EQ(ok("https://git.example/r.git", "https://other.example/c.git"), "https://other.example/c.git");
    EXPECT_EQ(ok("https://git.example/r.git", "git@git.example:c.git"), "git@git.example:c.git");
    EXPECT_TRUE(ok("https://git.example/r.git", "../../c.git").starts_with("error: ")) << ok("https://git.example/r.git", "../../c.git");
}

TEST(DOWNLOAD002, ASubmodulePathThatLeavesTheTreeIsRefused) {
    for (std::string p : {"..", "../x", "a/../../x", "/etc", "a//b", "./a", "a/.git", ".GIT/x", "a\\..\\b", ""}) {
        EXPECT_TRUE(git::SubmodulePathProblem(p)) << p;
    }
    for (std::string p : {"ext/c4core", "a", "a..b/c", ".github/x"}) EXPECT_FALSE(git::SubmodulePathProblem(p)) << p;
}

TEST(DOWNLOAD002, SparsePatternsSelectOnlyTheirDirectory) {
    EXPECT_EQ(git::SparsePattern("src"), "/src/");
    EXPECT_EQ(git::SparsePattern("./ext/c4core/"), "/ext/c4core/");
    EXPECT_EQ(git::SparsePattern("."), "/*");
    EXPECT_EQ(git::SparsePattern("a*b?[c]!#"), "/a\\*b\\?\\[c]\\!\\#/");
    EXPECT_EQ(git::SparsePattern("my dir"), "/my\\ dir/");
}

// git runs with none of the machine's configuration, hooks, credential
// helpers or prompts, and none of the environment but the proxies and
// TLS trust (DOWNLOAD-002, DOWNLOAD-001).
TEST(DOWNLOAD002, GitRunsWithAnIsolatedEnvironment) {
    git::Programs p;
    p.git = "/usr/bin/git";
    p.path = "/nix/bin:/usr/bin";
    git::Options o;
    o.env = {{"GIT_SSL_CAINFO", "/tmp/ca.pem"}};
    auto env = git::Environment(p, "/stage/tmp/home", "/stage/tmp/tmp",
                                {"HOME=/home/me", "GIT_DIR=/elsewhere", "GIT_CONFIG_PARAMETERS='core.hookspath'='/x'", "GIT_ASKPASS=/usr/bin/ask",
                                 "SSH_ASKPASS=/usr/bin/ask", "GITHUB_TOKEN=s3cret", "XDG_CONFIG_HOME=/home/me/.config", "https_proxy=http://proxy:3128",
                                 "NO_PROXY=localhost", "SSL_CERT_FILE=/etc/ssl/ca.pem", "PATH=/usr/bin", "GIT_SSL_CAINFO=/home/me/ca.pem",
                                 "GIT_SSL_NO_VERIFY=1"},
                                o);
    EXPECT_EQ(with(env, "HOME"), "/stage/tmp/home");
    EXPECT_EQ(with(env, "XDG_CONFIG_HOME"), "/stage/tmp/home/.config");
    EXPECT_EQ(with(env, "TMPDIR"), "/stage/tmp/tmp");
    EXPECT_EQ(with(env, "PATH"), "/nix/bin:/usr/bin");
    EXPECT_EQ(with(env, "GIT_CONFIG_NOSYSTEM"), "1");
    EXPECT_EQ(with(env, "GIT_CONFIG_GLOBAL"), "/dev/null");
    EXPECT_EQ(with(env, "GIT_CONFIG_SYSTEM"), "/dev/null");
    EXPECT_EQ(with(env, "GIT_TERMINAL_PROMPT"), "0");
    EXPECT_EQ(with(env, "GIT_ASKPASS"), "");
    EXPECT_EQ(with(env, "https_proxy"), "http://proxy:3128");
    EXPECT_EQ(with(env, "NO_PROXY"), "localhost");
    EXPECT_EQ(with(env, "SSL_CERT_FILE"), "/etc/ssl/ca.pem");
    EXPECT_EQ(with(env, "GIT_SSL_CAINFO"), "/tmp/ca.pem");  // the options', not the process's
    for (const char* gone : {"GIT_DIR", "GIT_CONFIG_PARAMETERS", "SSH_ASKPASS", "GITHUB_TOKEN", "GIT_SSL_NO_VERIFY"}) EXPECT_EQ(with(env, gone), "<unset>") << gone;
    std::size_t paths = std::count_if(env.begin(), env.end(), [](const auto& kv) { return kv.first == "PATH" || kv.first == "GIT_SSL_CAINFO"; });
    EXPECT_EQ(paths, 2u);
}

TEST(DOWNLOAD002, GitRunsWithoutHooksCredentialHelpersOrFiltersButLfs) {
    git::Programs p;
    p.git = "/usr/bin/git";
    p.lfs = "/usr/bin/git-lfs";
    auto args = git::ConfigArgs(p, false);
    auto has = [&](const std::vector<std::string>& a, const std::string& c) {
        for (std::size_t k = 0; k + 1 < a.size(); ++k) {
            if (a[k] == "-c" && a[k + 1] == c) return true;
        }
        return false;
    };
    for (const char* c : {"core.hooksPath=/dev/null", "credential.helper=", "core.autocrlf=false", "protocol.allow=never", "protocol.https.allow=always",
                          "protocol.ssh.allow=always"}) {
        EXPECT_TRUE(has(args, c)) << c;
    }
    for (const auto& a : args) EXPECT_FALSE(a.starts_with("filter.")) << a;
    auto lfs = git::ConfigArgs(p, true);
    EXPECT_TRUE(has(lfs, "filter.lfs.process='/usr/bin/git-lfs' filter-process"));
    EXPECT_TRUE(has(lfs, "filter.lfs.required=true"));
}
