// End-to-end tests of the java toolchain (JAVA-001) and of rule.java.library
// and rule.java.executable (JAVA-003), through the build session on real
// workspaces with the javac on PATH. The Maven repository is implemented in
// the test program (HTTPS with a test certificate, through a transport that
// trusts it), never the internet: it serves jars the tests compile with the
// JDK on PATH. They skip with a message on a machine without a JDK or
// without sandboxes; nix-shell provides a JDK 21 (shell.nix).
#include "engine/session.hpp"
#include "ident/java.hpp"
#include "ident/run.hpp"
#include "java/maven.hpp"
#include "java/primitives.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;
namespace java = jolt::java;

namespace {

std::string sha256(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

class JavaTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    // What the jobs' commands wrote to stdout and to stderr (ENGINE-006
    // rules 7 and 28).
    std::string jobStdout, jobStderr;
    std::string javac;    // the javac on PATH, its links followed
    std::string home;     // its JDK's home
    std::string version;  // as javac -version prints it: 21.0.13
    std::string major;    // 21
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    std::map<std::string, std::string> jars;    // by lock key
    std::string clientConf;
    std::optional<std::string> savedPath;
    // DOWNLOAD-003: what the repository requires in Authorization (nothing
    // if empty), the status it refuses others with, what it received, and
    // the client's environment with the secret (this process's if unset).
    std::string requiredAuth;
    int refusal = 401;
    std::vector<std::string> authorizations;
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto exe = OnPath("javac");
        if (!exe) GTEST_SKIP() << "no javac on PATH: the java toolchain isn't tested (JAVA-001)";
        javac = Canonical(*exe);
        home = Dir(Dir(javac));
        jolt::ident::OutputOptions o;
        o.with_stderr = true;
        auto v = jolt::ident::Output({javac, "-version"}, o);
        if (!v) GTEST_SKIP() << "javac -version failed";
        auto parsed = jolt::ident::JavacVersion(*v);
        if (!parsed) GTEST_SKIP() << "javac -version printed no version: " << *v;
        version = *parsed;
        major = version.substr(0, version.find('.'));
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
                requested.push_back(r.URL.Path.str());
                authorizations.push_back(r.Header.Get("Authorization").str());
                if (!requiredAuth.empty() && r.Header.Get("Authorization").str() != requiredAuth) {
                    w.WriteHeader(refusal);
                    return;
                }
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
        std::string h(gopp::os::Getenv("HOME").view());
        base = Join(h.empty() ? std::string(".") : h, ".cache", "jolt-tests",
                    "java-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        workspace("\"jdk\"");
        // Two Maven artifacts: com.example:strings, which depends on
        // com.example:base.
        mavenJar("com.example:base:2.0", {{"com/example/base/Base.java", "package com.example.base;\npublic final class Base {\n"
                                                                          "  public static String name(String n) { return n.toUpperCase(); }\n}\n"}});
        mavenJar("com.example:strings:1.0",
                 {{"com/example/strings/Strings.java", "package com.example.strings;\nimport com.example.base.Base;\npublic final class Strings {\n"
                                                       "  public static String shout(String s) { return Base.name(s) + \"!\"; }\n}\n"}},
                 {"com.example:base:2.0"});
        toolchain({"com.example:strings:1.0"});
        lock({{"com.example:strings:1.0", {"com.example:base:2.0"}}, {"com.example:base:2.0", {}}}, {"com.example:strings:1.0"});
        repository(server->URL.str() + "/maven2");
        // The library text and the program greeter (JAVA-003's Background).
        write("text/jolt.build", "task text {\n  use rule.java.library {\n    sources = [\"src/Words.java\"]\n    maven   = [\"com.example:strings\"]\n  }\n}\n");
        words("return Strings.shout(\"hello \" + who);");
        write("greeter/jolt.build", "task greeter {\n  requires = [text]\n  use rule.java.executable {\n    sources    = [\"src/Main.java\"]\n"
                                    "    main_class = \"example.greeter.Main\"\n  }\n}\n");
        write("greeter/src/Main.java", "package example.greeter;\nimport example.text.Words;\npublic final class Main {\n"
                                       "  public static void main(String[] args) {\n    System.out.println(Words.greet(args.length > 0 ? args[0] : \"world\"));\n  }\n}\n");
    }
    void TearDown() override {
        if (savedPath) gopp::os::Setenv("PATH", *savedPath);
        if (server) server->Close();
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void workspace(const std::string& toolchainList) {
        write("jolt.workspace", std::format("workspace {{\n  default_config = linux-amd64\n  rules          = \"rules\"\n}}\n"
                                            "config linux-amd64 {{\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = {}\n}}\n",
                                            toolchainList));
    }
    void toolchain(const std::vector<std::string>& artifacts, const std::string& v = {}) {
        std::string list;
        for (const auto& a : artifacts) list += (list.empty() ? "" : ", ") + std::format("\"{}\"", a);
        write("rules/java.rules", std::format("toolchain jdk : java {{\n  version   = \"{}\"\n  artifacts = [{}]\n  lock      = \"maven.lock\"\n}}\n",
                                              v.empty() ? major : v, list));
    }
    // Words.java of the task text, whose greet returns body's value.
    void words(const std::string& body) {
        write("text/src/Words.java", "package example.text;\n\nimport com.example.strings.Strings;\n\npublic final class Words {\n"
                                     "  public static String greet(String who) {\n    " +
                                         body + "\n  }\n}\n");
    }
    // Compiles sources with the JDK on PATH against the jars of deps, and
    // serves their jar at its path in the Maven layout.
    void mavenJar(const std::string& key, const std::vector<std::pair<std::string, std::string>>& sources, const std::vector<std::string>& deps = {}) {
        auto c = java::ParseKey(key);
        ASSERT_TRUE(c);
        // Files named without ':', the class path's separator.
        auto file = [](std::string k) {
            std::replace(k.begin(), k.end(), ':', '_');
            return k;
        };
        const std::string dir = Join(base, "maven", file(key));
        std::vector<std::string> argv = {javac, "-d", Join(dir, "classes")};
        std::string cp;
        for (const auto& d : deps) cp += (cp.empty() ? "" : ":") + Join(base, "maven", file(d) + ".jar");
        if (!cp.empty()) {
            argv.push_back("-cp");
            argv.push_back(cp);
        }
        for (const auto& [rel, text] : sources) {
            WriteFile(Join(dir, "src", rel), text);
            argv.push_back(Join(dir, "src", rel));
        }
        jolt::ident::OutputOptions o;
        o.with_stderr = true;
        std::string failed;
        o.failed_output = &failed;
        ASSERT_TRUE(jolt::ident::Output(argv, o)) << failed;
        const std::string jar = Join(base, "maven", file(key) + ".jar");
        ASSERT_FALSE(java::WriteJar(jar, Join(dir, "classes"), {}, ""));
        jars[key] = ReadFile(jar);
        served["/maven2/" + c->JarPath()] = jars[key];
    }
    // The lock of the toolchain's artifacts, with the hashes of the jars.
    void lock(const std::vector<std::pair<std::string, std::vector<std::string>>>& entries, const std::vector<std::string>& artifacts) {
        java::Lock l;
        l.input_hash = java::InputHash(artifacts, {}, {});
        for (const auto& [key, deps] : entries) {
            java::LockEntry e;
            e.coordinate = *java::ParseKey(key);
            e.sha256 = sha256(jars.at(key));
            e.deps = deps;
            l.entries[key] = e;
        }
        write("rules/maven.lock", java::WriteLock(l));
    }
    // client.conf's maven block (JAVA-001 rule 8).
    void repository(const std::string& url) {
        clientConf = Join(base, "client.conf");
        WriteFile(clientConf, std::format("maven {{\n  repository = \"{}\"\n}}\n", url));
    }
    SessionResult run(std::vector<std::string> requests, bool force = false) {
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
        o.force = force;
        o.print = [this](const std::string& s) { printed += s; };
        jobStdout.clear();
        jobStderr.clear();
        o.print_job = [this](const std::string& line, const std::vector<jolt::sandbox::OutputPart>& output) {
            printed += line + jolt::sandbox::JoinOutput(output);
            for (const auto& p : output) (p.to_stderr ? jobStderr : jobStdout) += p.data;
        };
        o.http.transport = server->Client().Transport;
        o.client_config = clientConf;
        if (environment) {
            o.environment = environment;
            o.machine_file = Join(base, "machine.conf");
        }
        return RunSession(o);
    }
    std::vector<std::string> requests() {
        std::lock_guard lock(mu);
        return requested;
    }
    // DOWNLOAD-003: client.conf with the maven block and a credentials
    // entry of kind for the repository's host, whose secret maven_token is
    // value in the client's environment.
    void credential(const std::string& kind, const std::string& value) {
        const std::string host = server->URL.str().substr(std::string("https://").size());
        std::string entry = "  \"" + host + "\" {\n    kind     = \"" + kind + "\"\n    secret   = \"maven_token\"\n";
        if (kind == "basic") entry += "    username = \"ci\"\n";
        WriteFile(clientConf, std::format("maven {{\n  repository = \"{}/maven2\"\n}}\ncredentials {{\n{}  }}\n}}\n", server->URL.str(), entry));
        WriteFile(Join(base, "machine.conf"), "");
        environment.emplace();
        for (const auto& kv : gopp::os::Environ()) {
            std::string e = kv.str();
            auto eq = e.find('=');
            if (eq == std::string::npos || e.starts_with("JOLT_SECRET_")) continue;
            environment->emplace_back(e.substr(0, eq), e.substr(eq + 1));
        }
        environment->emplace_back("JOLT_SECRET_MAVEN_TOKEN", value);
    }
    // Whether text appears in a file under dir.
    static bool inSomeFile(const std::string& dir, const std::string& text) {
        for (const auto& rel : WalkTree(dir)) {
            if (IsRegular(Join(dir, rel)) && ReadFile(Join(dir, rel)).find(text) != std::string::npos) return true;
        }
        return false;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::size_t count(const std::string& what) const {
        std::size_t n = 0;
        for (std::size_t at = printed.find(what); at != std::string::npos; at = printed.find(what, at + 1)) ++n;
        return n;
    }
    static void expectAll(const std::string& text, const std::vector<std::string>& parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64", rel); }
    // The fingerprints of an instance's jobs.
    static std::vector<std::string> fingerprintsOf(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name == instance) return i.fingerprints;
        }
        return {};
    }
    // Runs a program's launcher with sh, with JAVA_HOME set to the JDK's
    // home; what it prints.
    std::optional<std::string> launch(const std::string& launcher, const std::vector<std::string>& args) {
        auto sh = OnPath("sh");
        if (!sh) return std::nullopt;
        std::vector<std::string> argv = {*sh, launcher};
        argv.insert(argv.end(), args.begin(), args.end());
        jolt::ident::OutputOptions o;
        o.with_stderr = true;
        std::string failed;
        o.failed_output = &failed;
        o.env.emplace_back("JAVA_HOME", home);
        auto r = jolt::ident::Output(argv, o);
        if (!r) return "(failed) " + failed;
        return r;
    }
};

}  // namespace

TEST_F(JavaTest, JAVA001_S01_TheLockedJarsAreFetchedByJoltAndCheckedAgainstTheirHashes) {
    auto r = run({"text"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto got = requests();
    std::sort(got.begin(), got.end());
    EXPECT_EQ(got, (std::vector<std::string>{"/maven2/com/example/base/2.0/base-2.0.jar", "/maven2/com/example/strings/1.0/strings-1.0.jar"}));
    EXPECT_EQ(count("succeeded jdk@linux-amd64 java.artifacts"), 1u) << printed;
    // JAVA-003 S01: the library's jar.
    EXPECT_TRUE(IsRegular(out("text/java/text.jar"))) << printed;
}

TEST_F(JavaTest, JAVA001_S02_AnUnchangedLockFileIsFoundInTheCache) {
    ASSERT_EQ(run({"text"}).exit_code, 0) << printed;
    words("return Strings.shout(\"hi \" + who);");
    auto r = run({"text"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(requests().empty());
    EXPECT_EQ(count("java.artifacts ("), 0u) << printed;
    EXPECT_EQ(count("succeeded text@linux-amd64 java.compile"), 1u) << printed;
}

TEST_F(JavaTest, JAVA001_S03_ATamperedJarFailsTheFetch) {
    served["/maven2/com/example/strings/1.0/strings-1.0.jar"] = "not the jar";
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"com.example:strings", "1.0", sha256(jars.at("com.example:strings:1.0")), sha256("not the jar")});
    EXPECT_FALSE(IsRegular(out("text/java/text.jar")));
}

TEST_F(JavaTest, JAVA001_S04_AStaleLockIsAnErrorThatSaysToLockAgain) {
    toolchain({"com.example:strings:1.1"});
    auto r = run({"text"});
    EXPECT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"\"jdk\"", "rules/maven.lock", "jolt generate maven.lock jdk"});
    EXPECT_TRUE(requests().empty());
}

TEST_F(JavaTest, JAVA001_S05_ClientConfReplacesTheRepositoryWithoutChangingFingerprints) {
    served["/mirror/com/example/base/2.0/base-2.0.jar"] = jars.at("com.example:base:2.0");
    served["/mirror/com/example/strings/1.0/strings-1.0.jar"] = jars.at("com.example:strings:1.0");
    auto first = run({"text"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // Another repository, and a cache of its own: it fetches again, from it.
    repository(server->URL.str() + "/mirror");
    cache = Join(base, "cache2");
    auto second = run({"text"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    auto got = requests();
    std::sort(got.begin(), got.end());
    EXPECT_EQ(got, (std::vector<std::string>{"/mirror/com/example/base/2.0/base-2.0.jar", "/mirror/com/example/strings/1.0/strings-1.0.jar"}));
    // The same fingerprints, the java.artifacts job's among them, which
    // the task's instance declared.
    EXPECT_FALSE(fingerprintsOf(first, "text@linux-amd64").empty());
    EXPECT_EQ(fingerprintsOf(first, "text@linux-amd64"), fingerprintsOf(second, "text@linux-amd64"));
}

TEST_F(JavaTest, JAVA001_S06_ARepositoryWithoutHttpsIsRefused) {
    WriteFile(clientConf, "\nmaven {\n  repository = \"http://maven.example.com/releases\"\n}\n");
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 2) << printed;
    expectAll(errors(r), {"client.conf:3:", "http://maven.example.com/releases"});
    EXPECT_TRUE(requests().empty());
}

TEST_F(JavaTest, JAVA001_S07_TheJdksIdentityChangesTheFingerprintsOfTheJobsThatUseIt) {
    // A copy of the JDK outside the Nix store, first on PATH: a machine's
    // JDK identified by the files below its home (rule 2).
    const std::string copy = Join(base, "jdk");
    MkdirAll(copy);
    for (const auto& rel : WalkTree(home)) {
        const std::string from = Join(home, rel), to = Join(copy, rel);
        if (IsSymlink(from)) {
            Symlink(Readlink(from), to);
        } else if (IsDir(from)) {
            MkdirAll(to);
        } else {
            ASSERT_TRUE(CopyFile(from, to)) << from;
            Chmod(to, Perm(from) | 0200);
        }
    }
    std::string path(gopp::os::Getenv("PATH").view());
    savedPath = path;
    gopp::os::Setenv("PATH", Join(copy, "bin") + jolt::testing::PathSep + path);
    auto first = run({"text"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // Another file in the home: another JDK.
    WriteFile(Join(copy, "release"), ReadFile(Join(copy, "release")) + "JOLT_TEST=\"1\"\n");
    auto second = run({"text"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_EQ(count("succeeded text@linux-amd64 java.compile"), 1u) << printed;
    EXPECT_EQ(count("java.artifacts ("), 0u) << printed;
    EXPECT_NE(fingerprintsOf(first, "text@linux-amd64"), fingerprintsOf(second, "text@linux-amd64"));
}

TEST_F(JavaTest, JAVA001_S08_ASnapshotVersionIsAnEvaluationError) {
    toolchain({"com.example:util:1.0-SNAPSHOT"});
    auto r = run({"text"});
    EXPECT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"jdk", "com.example:util:1.0-SNAPSHOT", "rules/java.rules:3"});
}

TEST_F(JavaTest, JAVA001_S09_AMachineWithoutAMatchingJdkFailsTheBuildBeforeItStarts) {
    toolchain({"com.example:strings:1.0"}, "8");
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 2) << printed;
    expectAll(errors(r), {"\"jdk\"", "version 8", version});
    EXPECT_TRUE(requests().empty());
}

TEST_F(JavaTest, JAVA003_S01_S02_AnExecutableRunsWithItsDependenciesJars) {
    auto r = run({"greeter"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string launcher = out("greeter/bin/greeter");
    ASSERT_TRUE(IsRegular(launcher)) << printed;
    for (const char* lib : {"greeter.jar", "text.jar", "com.example_strings-1.0.jar", "com.example_base-2.0.jar"}) {
        EXPECT_TRUE(IsRegular(out(std::string("greeter/lib/greeter/") + lib))) << lib;  // DSL-037 rule 10
    }
    EXPECT_EQ(launch(launcher, {"ada"}).value_or("(no sh)"), "HELLO ADA!\n");
}

TEST_F(JavaTest, JAVA003_S03_TheSameInputsGiveAByteIdenticalJar) {
    ASSERT_EQ(run({"text"}).exit_code, 0) << printed;
    const std::string first = ReadFile(out("text/java/text.jar"));
    auto r = run({"text"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded text@linux-amd64 java.compile"), 1u) << printed;
    EXPECT_EQ(ReadFile(out("text/java/text.jar")), first);
}

TEST_F(JavaTest, JAVA003_S04_ChangingALibrarysSourceCompilesItsDependentsAgain) {
    ASSERT_EQ(run({"greeter"}).exit_code, 0) << printed;
    words("return Strings.shout(\"hey \" + who);");
    auto r = run({"greeter"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded text@linux-amd64 java.compile"), 1u) << printed;
    EXPECT_EQ(count("succeeded greeter@linux-amd64 java.compile"), 1u) << printed;
    EXPECT_EQ(count("java.artifacts ("), 0u) << printed;
    EXPECT_EQ(launch(out("greeter/bin/greeter"), {"ada"}).value_or("(no sh)"), "HEY ADA!\n");
}

TEST_F(JavaTest, JAVA003_S05_ACompileErrorFailsTheJobWithJavacsOutput) {
    words("return Strings.shout(\"hello \" + who)");  // no semicolon, on line 7
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"java.compile", "Words.java:7"});
}

// ENGINE-006 rules 7 and 28: javac's error, on its stderr, reaches the
// client as the job's stderr, through Jolt's Java helper.
TEST_F(JavaTest, ENGINE006_ACompileErrorOfJavacIsTheJobsStderr) {
    words("return Strings.shout(\"hello \" + who)");
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(jobStderr.find("Words.java:7"), std::string::npos) << "stderr:\n" << jobStderr << "\nstdout:\n" << jobStdout;
    EXPECT_EQ(jobStdout.find("Words.java:7"), std::string::npos) << jobStdout;
}

TEST_F(JavaTest, JAVA003_S06_AMavenArtifactThatIsntInTheLockIsAnEvaluationError) {
    write("text/jolt.build", "task text {\n  use rule.java.library {\n    sources = [\"src/Words.java\"]\n    maven   = [\"org.slf4j:slf4j-api\"]\n  }\n}\n");
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"\"text\"", "org.slf4j:slf4j-api", "\"jdk\"", "artifacts", "jolt generate maven.lock"});
}

TEST_F(JavaTest, JAVA003_S07_AMainClassThatIsntInTheJarFailsTheJob) {
    write("greeter/jolt.build", "task greeter {\n  requires = [text]\n  use rule.java.executable {\n    sources    = [\"src/Main.java\"]\n"
                                "    main_class = \"example.greeter.Missing\"\n  }\n}\n");
    auto r = run({"greeter"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"greeter", "java.compile", "example.greeter.Missing"});
}

TEST_F(JavaTest, JAVA003_S08_AnotherTaskRunsTheProgramAsAToolWithTheJdk) {
    // A rule's own job runs with the configuration's C/C++ toolchain.
    workspace("[\"gcc\", \"jdk\"]");
    write("rules/banner.rules", "rule banner {\n  tool greeter = task greeter\n  job {\n    outputs = [\"banner.txt\"]\n"
                                "    run     = [\"${greeter}\", \"${out}/banner.txt\"]\n  }\n  export banner { files = outputs(\".txt\") }\n}\n");
    write("banner/jolt.build", "task banner {\n  use rule.banner\n}\n");
    // The program writes its greeting to the file its argument names.
    write("greeter/src/Main.java", "package example.greeter;\nimport example.text.Words;\npublic final class Main {\n"
                                   "  public static void main(String[] args) throws Exception {\n"
                                   "    java.nio.file.Files.writeString(java.nio.file.Path.of(args[0]), Words.greet(System.getenv(\"JAVA_HOME\") != null ? \"tool\" : \"none\"));\n"
                                   "  }\n}\n");
    auto r = run({"banner"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string file = out("banner/banner/banner.txt");
    EXPECT_EQ(IsRegular(file) ? ReadFile(file) : "(none)", "HELLO TOOL!");
}

TEST_F(JavaTest, JAVA003_S09_AConfigurationWithoutAJavaToolchainIsAnError) {
    workspace("\"gcc\"");
    auto r = run({"text"});
    EXPECT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"\"text\"", "rule.java.library", "\"linux-amd64\""});
}

// rule.java.test (JAVA-004): JUnit Jupiter tests of the task text, run by
// the console launcher that shell.nix provides (JOLT_TEST_JAVA_JUNIT), which
// the test repository serves; they skip without it.
namespace {

constexpr const char* ConsoleKey = "org.junit.platform:junit-platform-console-standalone:1.11.3";

class JavaTestRuleTest : public JavaTest {
protected:
    void SetUp() override {
        JavaTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        std::string dir(gopp::os::Getenv("JOLT_TEST_JAVA_JUNIT").view());
        const std::string jar = Join(dir, "junit-platform-console-standalone-1.11.3.jar");
        if (dir.empty() || !IsRegular(jar)) GTEST_SKIP() << "JOLT_TEST_JAVA_JUNIT names no JUnit console launcher: rule.java.test isn't tested (JAVA-004)";
        jars[ConsoleKey] = ReadFile(jar);
        served["/maven2/" + java::ParseKey(ConsoleKey)->JarPath()] = jars[ConsoleKey];
        toolchain({"com.example:strings:1.0", "org.junit.platform:junit-platform-console-standalone:1.11.3"});
        lock({{"com.example:strings:1.0", {"com.example:base:2.0"}}, {"com.example:base:2.0", {}}, {ConsoleKey, {}}},
             {"com.example:strings:1.0", "org.junit.platform:junit-platform-console-standalone:1.11.3"});
        write("text/jolt.build", "task text {\n  use rule.java.library {\n    sources = [\"src/Words.java\"]\n    maven   = [\"com.example:strings\"]\n  }\n}\n\n"
                                 "task text.test {\n  requires = [text]\n  param parallel: bool = false\n  param filter: string = \"\"\n"
                                 "  param tags: string = \"\"\n  use rule.java.test {\n    sources  = [\"test/WordsTest.java\", \"test/SplitTest.java\"]\n"
                                 "    parallel = parallel\n    filter   = filter\n    tags     = tags\n  }\n}\n");
        write("text/test/WordsTest.java", "package example.text;\n\nimport static org.junit.jupiter.api.Assertions.assertEquals;\n\n"
                                          "import org.junit.jupiter.api.Tag;\nimport org.junit.jupiter.api.Test;\n\npublic class WordsTest {\n"
                                          "  @Test\n  void counts() {\n    assertEquals(\"HELLO ADA!\", Words.greet(\"ada\"));\n  }\n\n"
                                          "  @Tag(\"fast\")\n  @Test\n  void empty() {\n    assertEquals(\"HELLO !\", Words.greet(\"\"));\n  }\n}\n");
        split(2);
    }
    // SplitTest.commas expects "a,b" to split into n parts.
    void split(int n) {
        write("text/test/SplitTest.java", std::format("package example.text;\n\nimport static org.junit.jupiter.api.Assertions.assertEquals;\n\n"
                                                      "import org.junit.jupiter.api.Test;\n\npublic class SplitTest {{\n"
                                                      "  @Test\n  void commas() {{\n    assertEquals({}, \"a,b\".split(\",\").length);\n  }}\n}}\n",
                                                      n));
    }
    // The merged report of the instance whose output directory starts with
    // prefix.
    std::string report(const std::string& prefix) const {
        const std::string dir = Join(ws, ".jolt/out/linux-amd64");
        for (const auto& rel : WalkTree(dir)) {
            if (rel.starts_with(prefix) && rel.ends_with("/report/text.test.xml")) return ReadFile(Join(dir, rel));
        }
        return "(no report of " + prefix + ")";
    }
    static bool has(const std::string& text, const std::string& s) { return text.find(s) != std::string::npos; }
};

}  // namespace

TEST_F(JavaTestRuleTest, JAVA004_S01_TheTestsRunInOneJobAndGiveOneReport) {
    auto r = run({"text.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded text.test@linux-amd64 java.test"), 1u) << printed;
    EXPECT_EQ(count("java.list"), 0u) << printed;
    const std::string xml = report("text.test/");
    for (const char* t : {"counts", "empty", "commas"}) EXPECT_TRUE(has(xml, std::format("name=\"{}\"", t))) << t << "\n" << xml;
}

TEST_F(JavaTestRuleTest, JAVA004_S02_OneJobPerTestClassWithParallel) {
    auto r = run({"text.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded text.test:parallel=true@linux-amd64 java.list"), 1u) << printed;
    EXPECT_EQ(count("succeeded text.test:parallel=true@linux-amd64 java.test example.text.WordsTest"), 1u) << printed;
    EXPECT_EQ(count("succeeded text.test:parallel=true@linux-amd64 java.test example.text.SplitTest"), 1u) << printed;
    const std::string xml = report("text.test+parallel=true/");
    for (const char* t : {"counts", "empty", "commas"}) EXPECT_TRUE(has(xml, std::format("name=\"{}\"", t))) << t << "\n" << xml;
}

TEST_F(JavaTestRuleTest, JAVA004_S03_AFilterAndATagExpressionSelectTests) {
    auto r = run({"text.test:filter='.*WordsTest',tags=fast"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string xml = report("text.test+");
    EXPECT_TRUE(has(xml, "name=\"empty\"")) << xml;
    EXPECT_FALSE(has(xml, "name=\"counts\"")) << xml;
    EXPECT_FALSE(has(xml, "name=\"commas\"")) << xml;
}

TEST_F(JavaTestRuleTest, JAVA004_S04_AFailedTestNamesTheTestAndTheOtherClassesStillRun) {
    split(3);
    auto r = run({"text.test:parallel=true"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"text.test", "example.text.SplitTest", "example.text.SplitTest.commas"});
    EXPECT_EQ(count("succeeded text.test:parallel=true@linux-amd64 java.test example.text.WordsTest"), 1u) << printed;
    // The junit session artifact holds both classes' reports.
    std::string reports;
    const std::string dir = Join(ws, ".jolt/out/linux-amd64");
    for (const auto& rel : WalkTree(dir)) {
        if (rel.starts_with("text.test+parallel=true/") && rel.ends_with(".report")) reports += ReadFile(Join(dir, rel));
    }
    EXPECT_TRUE(has(reports, "WordsTest")) << reports;
    EXPECT_TRUE(has(reports, "SplitTest")) << reports;
}

TEST_F(JavaTestRuleTest, JAVA004_S05_OnlyTheFailedClassRunsAgain) {
    split(3);
    ASSERT_EQ(run({"text.test:parallel=true"}).exit_code, 1) << printed;
    auto r = run({"text.test:parallel=true"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(count("java.test example.text.WordsTest ("), 0u) << printed;
    EXPECT_EQ(count("failed text.test:parallel=true@linux-amd64 java.test example.text.SplitTest"), 1u) << printed;
}

TEST_F(JavaTestRuleTest, JAVA004_S06_ALockWithoutTheConsoleLauncherIsAnEvaluationError) {
    toolchain({"com.example:strings:1.0"});
    lock({{"com.example:strings:1.0", {"com.example:base:2.0"}}, {"com.example:base:2.0", {}}}, {"com.example:strings:1.0"});
    auto r = run({"text.test"});
    EXPECT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"\"text.test\"", "\"jdk\"", "junit-platform-console-standalone", "artifacts", "jolt generate maven.lock"});
}

TEST_F(JavaTestRuleTest, JAVA004_S07_AConsoleLauncherBefore1_10IsAnEvaluationError) {
    const std::string old = "org.junit.platform:junit-platform-console-standalone:1.9.3";
    jars[old] = jars[ConsoleKey];
    toolchain({"com.example:strings:1.0", old});
    lock({{"com.example:strings:1.0", {"com.example:base:2.0"}}, {"com.example:base:2.0", {}}, {old, {}}}, {"com.example:strings:1.0", old});
    auto r = run({"text.test"});
    EXPECT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"\"text.test\"", "1.9.3"});
}

// JAVA-003 rule 3: the artifact java holds the task's Maven artifacts with
// their versions from the lock, as the lock keys them.
TEST_F(JavaTest, JAVA003_TheJavaArtifactHoldsTheMavenArtifactsWithTheirVersions) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    o.client_config = clientConf;
    auto r = InspectTask(o, "text", InspectLevel::instance);
    std::string why;
    for (const auto& e : r.errors) why += e + "\n";
    ASSERT_EQ(r.exit_code, 0) << why;
    ASSERT_TRUE(r.inspection);
    auto java = r.inspection->artifacts.find("java");
    ASSERT_NE(java, r.inspection->artifacts.end());
    std::vector<std::string> maven;
    for (const auto& v : java->second.at("maven").items) maven.push_back(v.Plain());
    EXPECT_EQ(maven, (std::vector<std::string>{"com.example:strings:1.0"}));
}

// ---- DOWNLOAD-003: a private Maven repository

// java.artifacts sends the repository host's bearer token with every
// request (rule 2), and the value is nowhere in the output, the build's
// files or the cache (rule 6).
TEST_F(JavaTest, DOWNLOAD003_JavaArtifactsFetchFromAPrivateRepositoryWithItsToken) {
    const std::string token = "s3cr3t-maven";
    requiredAuth = "Bearer " + token;
    credential("bearer", token);
    auto r = run({"text"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded jdk@linux-amd64 java.artifacts"), 1u) << printed;
    std::vector<std::string> auths;
    {
        std::lock_guard lock(mu);
        auths = authorizations;
    }
    ASSERT_FALSE(auths.empty());
    for (const auto& a : auths) EXPECT_EQ(a, requiredAuth);
    EXPECT_EQ(printed.find(token), std::string::npos) << printed;
    EXPECT_FALSE(inSomeFile(cache, token));
    EXPECT_FALSE(inSomeFile(Join(ws, ".jolt"), token));
}

// A refused request names the host and the status, and says to add an
// entry when none was sent (rule 5).
TEST_F(JavaTest, DOWNLOAD003_ARefusedJarSaysToAddACredential) {
    requiredAuth = "Bearer something";
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string host = server->URL.str().substr(std::string("https://").size());
    expectAll(errors(r), {"java.artifacts", host, "401", "add an entry for the host to the credentials block"});
}

// A 403 with a basic credential names the kind and the secret, never the
// value or its base64 (rules 5 and 6).
TEST_F(JavaTest, DOWNLOAD003_AForbiddenJarNamesTheCredentialSentButNotItsValue) {
    const std::string value = "wr0ng-maven-pw";
    requiredAuth = "Bearer other";
    refusal = 403;
    credential("basic", value);
    auto r = run({"text"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    expectAll(e, {"java.artifacts", "403", "basic", "maven_token"});
    EXPECT_EQ(e.find(value), std::string::npos) << e;
    EXPECT_EQ(printed.find(value), std::string::npos) << printed;
}

// DSL-031: the jobs a for each over outputs("<dir>/<pattern>") creates get
// the java toolchain as declared jobs do (the user's decision of
// 2026-12-19): a java.compile created per generated source compiles with
// the JDK against the jars of the toolchain's lock, whose java.artifacts
// job is declared once a created job reads it, as no declared job does.
TEST_F(JavaTest, DSL031_CreatedJavaJobsUseTheJavaToolchain) {
    // Its creating job runs python, which a configuration runs with a C/C++
    // toolchain named.
    workspace("[\"gcc\", \"jdk\"]");
    write("rules/shout.rules", R"(rule shout {
  job {
    outputs = ["src/"]
    run     = python {
      (out / "src").mkdir()
      for name in ["Ada", "Bob"]:
          (out / "src" / (name + ".java")).write_text(
              "package gen;\nimport com.example.strings.Strings;\npublic final class " + name + " {\n"
              "  public static String go() { return Strings.shout(" + name + ".class.getSimpleName()); }\n}\n")
    }
  }
  for each f in outputs("src/*.java") {
    job java.compile {
      sources = [f]
      maven   = ["com.example:strings"]
      name    = f.stem
    }
  }
  export java { jar: list<path> = outputs(".jar") }
}
)");
    write("gen/jolt.build", "task gen {\n  use rule.shout\n}\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded jdk@linux-amd64 java.artifacts"), 1u) << printed;
    for (const char* jar : {"Ada.jar", "Bob.jar"}) EXPECT_TRUE(IsRegular(out(std::string("gen/java/") + jar))) << jar << "\n" << printed;
}
