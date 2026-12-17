// End-to-end tests of the perl toolchain with pure-Perl CPAN distributions
// pinned by their hashes (PERL-001), through the build session on real
// workspaces with the perl on PATH. The CPAN mirror is implemented in the
// test program (HTTPS with a test certificate, through a transport that
// trusts it), never the internet: it serves distribution archives the
// tests make.
#include "engine/session.hpp"
#include "ident/index.hpp"
#include "ident/perl.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

std::string sha256(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

// A .tar.gz of files, by path.
std::string tarGz(const std::vector<std::pair<std::string, std::string>>& files) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    for (const auto& [name, content] : files) {
        tar::Header h;
        h.Name = gopp::string(name);
        h.Typeflag = tar::TypeReg;
        h.Mode = 0644;
        h.Size = static_cast<gopp::int64>(content.size());
        EXPECT_FALSE(tw->WriteHeader(h));
        EXPECT_FALSE(gopp::io::WriteString(*tw, content).second);
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// What perl -e code prints, or nothing.
std::optional<std::string> perl(const std::string& exe, const std::string& code) {
    auto [out, err] = gopp::os::exec::Command(exe, "-e", code)->Output();
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(out));
}

class PerlToolchainTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::string perlExe;         // the perl on PATH
    std::string version, minor;  // its version: 5.42.3 and 5.42
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    std::map<std::string, std::string> archives;  // by path below authors/id/
    std::optional<std::string> mirror;           // the client's CPAN_MIRROR; the server's if unset
    std::optional<std::string> savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto exe = OnPath("perl");
        if (!exe) GTEST_SKIP() << "no perl on PATH";
        perlExe = *exe;
        auto v = perl(perlExe, "printf '%vd', $^V");
        if (!v || v->empty()) GTEST_SKIP() << "perl doesn't report its version";
        version = *v;
        minor = version.substr(0, version.find('.', version.find('.') + 1));
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
                requested.push_back(r.URL.Path.str());
                if (auto it = served.find(r.URL.Path.str()); it != served.end()) {
                    body = it->second;
                    found = true;
                }
            }
            if (!found) {
                w.WriteHeader(404);
                gopp::io::WriteString(w, "not found");
                return;
            }
            gopp::io::WriteString(w, body);
        }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "perltoolchain-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64
  rules          = "rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "perl538"]
}
config linux-amd64-old {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "perl538old"]
}
config linux-amd64-plain {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-nix {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "perl"]
}
)");
        toolchains(minor);
        // The task gen, whose job runs gen.pl with the toolchain's perl.
        write("rules/gen.rules", R"(rule gen {
  param script: path
  job {
    inputs  = [script]
    outputs = ["greeting.txt"]
    run     = ["${toolchain.perl}", script, "${out}/greeting.txt"]
  }
  export gen { files = outputs(".txt") }
}
)");
        write("gen/jolt.build", "task gen {\n  use rule.gen {\n    script = \"gen.pl\"\n  }\n}\n");
        // It prints perl's version, Try::Tiny's and whether Try::Tiny came
        // from the library directory on PERL5LIB.
        script("use Try::Tiny;\n"
               "my $lib = $ENV{PERL5LIB} // '';\n"
               "my $from = length($lib) && index($INC{'Try/Tiny.pm'}, \"$lib/\") == 0 ? 'lib' : 'elsewhere';\n"
               "say(sprintf('%vd', $^V) . \" $Try::Tiny::VERSION $from\");\n");
        dist("E/ET/ETHER", "Try-Tiny", "0.31", {{"lib/Try/Tiny.pm", "package Try::Tiny;\nour $VERSION = '0.31';\n1;\n"}});
        dist("E/ET/ETHER", "Try-Tiny", "0.30", {{"lib/Try/Tiny.pm", "package Try::Tiny;\nour $VERSION = '0.30';\n1;\n"}});
        lock("rules/cpan.lock", {"E/ET/ETHER/Try-Tiny-0.31.tar.gz"});
        lock("rules/cpan-old.lock", {"E/ET/ETHER/Try-Tiny-0.30.tar.gz"});
    }
    void TearDown() override {
        if (savedPath) gopp::os::Setenv("PATH", *savedPath);
        gopp::os::Unsetenv("PERL5LIB");
        if (server) server->Close();
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void toolchains(const std::string& v, const std::string& more = {}) {
        write("rules/toolchains.rules", std::format("toolchain perl538 : perl {{\n  version = \"{}\"\n  modules = \"cpan.lock\"\n}}\n"
                                                    "toolchain perl538old : perl {{\n  version = \"{}\"\n  modules = \"cpan-old.lock\"\n}}\n{}",
                                                    v, v, more));
    }
    // gen.pl: code, then its output written to the file its argument names.
    void script(const std::string& code) {
        write("gen/gen.pl", "use strict;\nuse warnings;\nmy $out = shift;\nopen(my $f, '>', $out) or die \"$out: $!\";\nsub say { print $f @_; }\n" +
                                code + "close($f) or die;\n");
    }
    // A distribution's archive, with its files below <name>-<version>/, and
    // META.json if given.
    std::string dist(const std::string& author, const std::string& name, const std::string& v, std::vector<std::pair<std::string, std::string>> files,
                     const std::string& meta = {}) {
        const std::string top = name + "-" + v;
        if (!meta.empty()) files.emplace_back("META.json", meta);
        files.emplace_back("Makefile.PL", "die 'never run';\n");
        for (auto& [path, _] : files) path = top + "/" + path;
        const std::string path = std::format("{}/{}.tar.gz", author, top);
        archives[path] = tarGz(files);
        served["/authors/id/" + path] = archives[path];
        return path;
    }
    void lock(const std::string& rel, const std::vector<std::string>& paths) {
        std::string text = "# pinned by their hashes\n";
        for (const auto& p : paths) text += std::format("{} --hash=sha256:{}\n", p, sha256(archives.at(p)));
        write(rel, text);
    }
    // A copy of the perl on PATH outside the Nix store, first on PATH: a
    // machine's perl identified by its files (PERL-001 rule 2).
    std::string machinePerl() {
        auto [real, err] = gopp::filepath::EvalSymlinks(perlExe);
        EXPECT_FALSE(err);
        const std::string dir = Join(base, "machine", "bin");
        MkdirAll(dir);
        const std::string copy = Join(dir, "perl");
        EXPECT_TRUE(CopyFile(real.str(), copy));
        EXPECT_TRUE(Chmod(copy, 0755));
        std::string path(gopp::os::Getenv("PATH").view());
        if (!savedPath) savedPath = path;
        gopp::os::Setenv("PATH", dir + ":" + path);
        return copy;
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        {
            std::lock_guard lock(mu);
            requested.clear();
        }
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.cpan_mirror = mirror.value_or(server->URL.str());
        return RunSession(o);
    }
    std::vector<std::string> requests() {
        std::lock_guard lock(mu);
        return requested;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string greeting(const std::string& config = "linux-amd64") const {
        std::string p = Join(ws, ".jolt/out", config, "gen/gen/greeting.txt");
        return IsRegular(p) ? ReadFile(p) : std::string("(no ") + p + ")";
    }
    static std::vector<std::string> fingerprints(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name == instance) return i.fingerprints;
        }
        return {};
    }
    std::size_t count(const std::string& what) const {
        std::size_t n = 0;
        for (std::size_t at = printed.find(what); at != std::string::npos; at = printed.find(what, at + 1)) ++n;
        return n;
    }
    std::string logs() const {
        std::string s;
        for (const auto& rel : WalkTree(Join(ws, ".jolt/log"))) {
            if (IsRegular(Join(ws, ".jolt/log", rel))) s += ReadFile(Join(ws, ".jolt/log", rel));
        }
        return s;
    }
    static void expectAll(const std::string& text, const std::vector<std::string>& parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
    // The perl a task "builds": the test program as a relocatable perl whose
    // privlib and archlib lie in the task's artifact (rule 12), or privlib
    // instead if given; its job sees nothing of the machine's perl.
    void taskPerl(const std::string& privlib = {}) {
        HelperOnPath();  // host jolttest
        write("jolt.workspace", ReadFile(Join(ws, "jolt.workspace")) + R"(config linux-amd64-built {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "perlbuilt"]
}
)");
        toolchains(minor, "toolchain perlbuilt : perl {\n  task = perl.build\n}\n");
        write("rules/perlbuild.rules", std::format(R"(host jolttest
rule perlbuild {{
  use host.jolttest
  job {{
    outputs = ["install/"]
    run     = ["${{host.jolttest}}", "__jolt-test", "fake-perl", "${{host.jolttest}}", "${{out}}/install", "5.99.1"{}]
  }}
}}
)",
                                                   privlib.empty() ? std::string() : ", \"" + privlib + "\""));
        write("perl.build/jolt.build", R"(task perl.build {
  use rule.perlbuild
  export toolchain {
    kind = "perl"
    perl = "install/bin/fake-perl"
  }
}
)");
    }
};

}  // namespace

TEST_F(PerlToolchainTest, PERL001_S01_AJobRunsTheConfigurationsPerlWithItsModules) {
    auto r = run({"gen@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    // One perl.fetch job fetches the archive, and no other file.
    EXPECT_EQ(requests(), (std::vector<std::string>{"/authors/id/E/ET/ETHER/Try-Tiny-0.31.tar.gz"}));
    EXPECT_EQ(count("succeeded perl538@linux-amd64 perl.fetch"), 1u) << printed;
    EXPECT_EQ(count("succeeded perl538@linux-amd64 perl.lib"), 1u) << printed;
    EXPECT_EQ(greeting(), version + " 0.31 lib");
}

TEST_F(PerlToolchainTest, PERL001_S02_TheLibraryIsFoundInTheCacheWhileTheInterpreterAndTheModulesFileAreUnchanged) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed << logs();
    script("use Try::Tiny;\nsay(\"again $Try::Tiny::VERSION\");\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(greeting(), "again 0.31");
    EXPECT_TRUE(requests().empty());
    EXPECT_EQ(count("perl.fetch ("), 0u) << printed;
    EXPECT_EQ(count("perl.lib ("), 0u) << printed;
    // A change of the modules file fetches again.
    write("rules/cpan.lock", ReadFile(Join(ws, "rules/cpan.lock")) + "\n");
    r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(requests().empty());
}

TEST_F(PerlToolchainTest, PERL001_S03_TwoConfigurationsWithDifferentModulesBuildSideBySide) {
    auto r = run({"gen@linux-amd64", "gen@linux-amd64-old"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("perl.lib ("), 2u) << printed;
    EXPECT_EQ(greeting("linux-amd64"), version + " 0.31 lib");
    EXPECT_EQ(greeting("linux-amd64-old"), version + " 0.30 lib");
    auto a = fingerprints(r, "gen@linux-amd64"), b = fingerprints(r, "gen@linux-amd64-old");
    ASSERT_FALSE(a.empty());
    ASSERT_FALSE(b.empty());
    EXPECT_NE(a.front(), b.front());
}

// The machine's modules: PERL5LIB of the user's environment reaches neither
// the toolchain's discovery nor the job (PERL-001 rule 2). The vendor and
// site directories of a perl outside the Nix store aren't among its core
// library directories (PERL001.TheCoreLibraryDirectories).
TEST_F(PerlToolchainTest, PERL001_S04_TheMachinesVendorAndSiteModulesAreNotVisible) {
    const std::string site = Join(base, "site");
    WriteFile(Join(site, "YAML", "Tiny.pm"), "package YAML::Tiny;\n1;\n");
    gopp::os::Setenv("PERL5LIB", site);
    script("use YAML::Tiny;\nsay('loaded');\n");
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r) + printed + logs(), {"Can't locate YAML/Tiny.pm in @INC"});
}

TEST_F(PerlToolchainTest, PERL001_S05_AChangeOfTheMachinesPerlChangesTheToolchainsIdentity) {
    const std::string copy = machinePerl();
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    const auto before = fingerprints(r, "gen@linux-amd64");
    // Another build of the same version: other bytes.
    {
        std::string bytes = ReadFile(copy);
        WriteFile(copy, bytes + std::string(16, '\0'));
        ASSERT_TRUE(Chmod(copy, 0755));
    }
    r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("perl.fetch ("), 0u) << printed;
    EXPECT_EQ(count("succeeded perl538@linux-amd64 perl.lib"), 1u) << printed;
    EXPECT_TRUE(requests().empty());
    EXPECT_NE(fingerprints(r, "gen@linux-amd64"), before);
    EXPECT_EQ(greeting(), version + " 0.31 lib");
}

TEST_F(PerlToolchainTest, PERL001_S06_AnEntryWithoutAHashIsAnEvaluationError) {
    write("rules/cpan.lock", "# pinned\nE/ET/ETHER/Try-Tiny-0.31.tar.gz\n");
    auto r = run({"gen"});
    EXPECT_NE(r.exit_code, 0);
    expectAll(errors(r), {"rules/cpan.lock:2", "\"E/ET/ETHER/Try-Tiny-0.31.tar.gz\""});
    EXPECT_TRUE(requests().empty());
    EXPECT_EQ(count("perl.fetch"), 0u) << printed;
}

TEST_F(PerlToolchainTest, PERL001_S07_AnArchiveWhoseHashDiffersFailsThePerlFetchJob) {
    const std::string expected = sha256(archives.at("E/ET/ETHER/Try-Tiny-0.31.tar.gz"));
    const std::string other = "other bytes";
    served["/authors/id/E/ET/ETHER/Try-Tiny-0.31.tar.gz"] = other;
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"perl538@linux-amd64 perl.fetch", "Try-Tiny-0.31.tar.gz", expected, sha256(other)});
    EXPECT_EQ(count("perl.lib ("), 0u) << printed;
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/linux-amd64/gen/gen/greeting.txt")));
}

TEST_F(PerlToolchainTest, PERL001_S08_ADistributionWithXsCodeFailsThePerlLibJob) {
    dist("J/JS/JSTOWE", "TermReadKey", "2.38", {{"ReadKey.xs", "/* XS */\n"}, {"ReadKey.pm", "package Term::ReadKey;\n1;\n"}});
    lock("rules/cpan.lock", {"E/ET/ETHER/Try-Tiny-0.31.tar.gz", "J/JS/JSTOWE/TermReadKey-2.38.tar.gz"});
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"perl538@linux-amd64 perl.lib", "TermReadKey-2.38.tar.gz", "only pure-Perl distributions are installed"});
    // A distribution that declares dynamic_config true, too.
    dist("X/XX/XXX", "Dyn", "1.0", {{"lib/Dyn.pm", "package Dyn;\n1;\n"}}, R"({"name":"Dyn","dynamic_config":1})");
    lock("rules/cpan.lock", {"E/ET/ETHER/Try-Tiny-0.31.tar.gz", "X/XX/XXX/Dyn-1.0.tar.gz"});
    r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"Dyn-1.0.tar.gz", "dynamic_config", "only pure-Perl distributions are installed"});
}

TEST_F(PerlToolchainTest, PERL001_S09_AMissingRuntimePrerequisiteFailsThePerlLibJob) {
    const std::string meta = R"({"name":"Moo","dynamic_config":0,"prereqs":{"runtime":{"requires":{"perl":"5.006","strict":"0","Role::Tiny":"2.002004"}}}})";
    dist("H/HA/HAARG", "Moo", "2.005005", {{"lib/Moo.pm", "package Moo;\n1;\n"}}, meta);
    lock("rules/cpan.lock", {"H/HA/HAARG/Moo-2.005005.tar.gz"});
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"perl538@linux-amd64 perl.lib", "Moo", "Role::Tiny", "rules/cpan.lock"});
    // With Role::Tiny pinned too, and strict from the core library, it installs.
    dist("H/HA/HAARG", "Role-Tiny", "2.002004", {{"lib/Role/Tiny.pm", "package Role::Tiny;\n1;\n"}});
    lock("rules/cpan.lock", {"E/ET/ETHER/Try-Tiny-0.31.tar.gz", "H/HA/HAARG/Moo-2.005005.tar.gz", "H/HA/HAARG/Role-Tiny-2.002004.tar.gz"});
    r = run({"gen"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
}

TEST_F(PerlToolchainTest, PERL001_S10_AMirrorThatIsntHttpsFailsThePerlFetchJob) {
    mirror = "http://cpan.example.com";
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"perl538@linux-amd64 perl.fetch", "CPAN_MIRROR", "\"http://cpan.example.com\""});
    EXPECT_TRUE(requests().empty());
}

TEST_F(PerlToolchainTest, PERL001_S11_AConfigurationThatNamesNoPerlUsesTheBuiltinPerl) {
    const std::string copy = machinePerl();
    script("my $ok = eval { require Try::Tiny; 1 } ? 'with' : 'without';\nsay(sprintf('%vd', $^V) . \" $ok\");\n");
    auto r = run({"gen@linux-amd64-plain"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("perl.fetch"), 0u) << printed;
    EXPECT_EQ(count("perl.lib"), 0u) << printed;
    EXPECT_TRUE(requests().empty());
    EXPECT_EQ(greeting("linux-amd64-plain"), version + " without");
    // Its fingerprint covers the identity of that perl.
    const auto before = fingerprints(r, "gen@linux-amd64-plain");
    WriteFile(copy, ReadFile(copy) + std::string(16, '\0'));
    ASSERT_TRUE(Chmod(copy, 0755));
    r = run({"gen@linux-amd64-plain"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_NE(fingerprints(r, "gen@linux-amd64-plain"), before);
}

// The perl of nix-shell is a Nix perl (shell.nix): identified by its kind,
// its version and the sorted names of its store paths (IDENT-001 rule 12),
// with its @INC, the one it was built with, readable in its closure.
// Whether a perl built with perl.withPackages loads Try::Tiny from the
// store isn't tested: shell.nix provides no such perl.
TEST_F(PerlToolchainTest, PERL001_S13_ANixPerlIsIdentifiedByItsStorePaths) {
    auto [real, err] = gopp::filepath::EvalSymlinks(perlExe);
    if (err || !real.str().starts_with("/nix/store/")) GTEST_SKIP() << perlExe << " isn't a Nix perl";
    jolt::ident::WorkspaceIndex index(Join(base, "index-root"), Join(base, "index"));
    auto found = jolt::ident::DiscoverPerl(perlExe, index, Join(base, "discover"));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::PerlToolchain>(found)) << std::get<std::string>(found);
    const auto& t = std::get<jolt::ident::PerlToolchain>(found);
    EXPECT_EQ(t.version, version);
    ASSERT_FALSE(t.store_paths.empty());
    EXPECT_EQ(t.identity, jolt::ident::PerlNixIdentity(version, t.store_paths));
    script("use File::Spec;\nsay(sprintf('%vd', $^V) . ' ' . ($INC{'File/Spec.pm'} =~ m{^/nix/store/} ? 'store' : 'elsewhere'));\n");
    auto r = run({"gen@linux-amd64-nix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(greeting("linux-amd64-nix"), version + " store");
}

TEST_F(PerlToolchainTest, PERL001_S14_ATaskProvidesThePerl) {
    // gen's job runs the task's perl, which reads its version from its
    // privlib, in its artifact.
    taskPerl();
    auto r = run({"gen@linux-amd64-built"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(greeting("linux-amd64-built"), "5.99.1 built");
    EXPECT_LT(printed.find("perl.build"), printed.find("succeeded gen@linux-amd64-built")) << printed;
    EXPECT_EQ(count("perl.fetch"), 0u) << printed;
    // Its identity is its kind and the fingerprints of the task's jobs: a
    // change of the task's job changes the fingerprint of gen's.
    const auto before = fingerprints(r, "gen@linux-amd64-built");
    std::string rules = ReadFile(Join(ws, "rules/perlbuild.rules"));
    rules.replace(rules.find("5.99.1"), 6, "5.99.2");
    write("rules/perlbuild.rules", rules);
    r = run({"gen@linux-amd64-built"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_NE(fingerprints(r, "gen@linux-amd64-built"), before);
    EXPECT_EQ(greeting("linux-amd64-built"), "5.99.2 built");
}

TEST_F(PerlToolchainTest, PERL001_S15_ATasksPerlWhoseLibraryLiesOutsideItsArtifactFailsTheJobsThatUseIt) {
    taskPerl("/usr/share/perl/5.40");
    auto r = run({"gen@linux-amd64-built"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string all = errors(r) + printed;
    expectAll(all, {"perl.build", "/usr/share/perl/5.40", "privlib"});
    // It failed before its commands ran: no greeting.
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/linux-amd64-built/gen/gen/greeting.txt"))) << all;
}
