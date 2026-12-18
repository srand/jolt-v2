// End-to-end tests of jolt generate maven.lock (JAVA-002) on real workspaces. The
// Maven repository is implemented in the test program (HTTPS with a test
// certificate, through a transport that trusts it), never the internet: it
// serves the POMs and jars of JAVA-002's Background. No JDK is needed.
#include "engine/maven_lock.hpp"
#include "java/maven.hpp"
#include "java/resolve.hpp"
#include "sandbox/helper.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <format>
#include <map>
#include <optional>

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

// A dependency of a POM: groupId:artifactId:version, with scope and type
// if given.
struct PomDep {
    PomDep(std::string c, std::string s = {}, std::string t = {}) : coordinate(std::move(c)), scope(std::move(s)), type(std::move(t)) {}
    std::string coordinate;
    std::string scope, type;
};

class MavenLockTest : public ::testing::Test {
protected:
    std::string base, ws;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::map<std::string, std::string> served;  // by path; others are 404
    // DOWNLOAD-003: what the repository requires in Authorization (nothing
    // if empty), the status it refuses others with, what it received, and
    // the secret maven_token of the client's environment.
    std::string requiredAuth;
    int refusal = 401;
    std::vector<std::string> authorizations;
    std::optional<std::string> secret;

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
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
                    "mavenlock-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        MkdirAll(ws);
        write("jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
        WriteFile(Join(base, "client.conf"), std::format("maven {{\n  repository = \"{}/maven2\"\n}}\n", server->URL.str()));
        // JAVA-002's Background.
        artifact("com.example:app-lib:1.0", {{"com.example:util:1.2"}, {"com.example:json:2.0"}});
        artifact("com.example:json:2.0", {{"com.example:util:1.5"}, {"com.example:mock:1.0", "test"}});
        for (const char* v : {"1.2", "1.3", "1.4", "1.5"}) artifact(std::string("com.example:util:") + v, {});
        artifact("com.example:mock:1.0", {});
        definition("artifacts = [\"com.example:app-lib:1.0\"]");
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void definition(const std::string& settings) { write("rules/java.rules", "toolchain jdk21 : java {\n  " + settings + "\n  lock = \"maven.lock\"\n}\n"); }
    static std::string pomOf(const java::Coordinate& c, const std::vector<PomDep>& deps, const std::string& more = {}) {
        std::string ds;
        for (const auto& d : deps) {
            auto dc = *java::ParseCoordinate(d.coordinate);
            ds += std::format("    <dependency>\n      <groupId>{}</groupId>\n      <artifactId>{}</artifactId>\n      <version>{}</version>\n", dc.group,
                              dc.artifact, dc.version);
            if (!d.scope.empty()) ds += "      <scope>" + d.scope + "</scope>\n";
            if (!d.type.empty()) ds += "      <type>" + d.type + "</type>\n";
            ds += "    </dependency>\n";
        }
        return std::format("<?xml version=\"1.0\"?>\n<project>\n  <modelVersion>4.0.0</modelVersion>\n  <groupId>{}</groupId>\n  "
                           "<artifactId>{}</artifactId>\n  <version>{}</version>\n{}  <dependencies>\n{}  </dependencies>\n</project>\n",
                           c.group, c.artifact, c.version, more, ds);
    }
    // A POM and a jar of the artifact, served at their paths.
    void artifact(const std::string& coordinate, const std::vector<PomDep>& deps, const std::string& more = {}) {
        auto c = *java::ParseCoordinate(coordinate);
        served["/maven2/" + c.VersionDir() + "/" + c.artifact + "-" + c.version + ".pom"] = pomOf(c, deps, more);
        served["/maven2/" + c.JarPath()] = jar(c);
    }
    static std::string jar(const java::Coordinate& c) { return "jar of " + c.Key(); }
    MavenLockResult lock(std::vector<std::string> names = {"jdk21"}) {
        printed.clear();
        MavenLockOptions o;
        o.cwd = ws;
        o.toolchains = std::move(names);
        o.client_config = Join(base, "client.conf");
        o.tmp = Join(base, "tmp");
        o.http.transport = server->Client().Transport;
        o.print = [this](const std::string& s) { printed += s; };
        // No machine file, and an environment without secrets but maven_token's.
        o.machine_file = Join(base, "machine.conf");
        o.environment.emplace();
        if (secret) o.environment->emplace_back("JOLT_SECRET_MAVEN_TOKEN", *secret);
        return MavenLock(o);
    }
    // DOWNLOAD-003: client.conf's credentials entry of kind for the
    // repository's host, with the secret maven_token.
    void credential(const std::string& kind, const std::string& value) {
        const std::string host = server->URL.str().substr(std::string("https://").size());
        std::string entry = "  \"" + host + "\" {\n    kind     = \"" + kind + "\"\n    secret   = \"maven_token\"\n";
        if (kind == "basic") entry += "    username = \"ci\"\n";
        WriteFile(Join(base, "client.conf"),
                  std::format("maven {{\n  repository = \"{}/maven2\"\n}}\ncredentials {{\n{}  }}\n}}\n", server->URL.str(), entry));
        secret = value;
    }
    java::Lock written() const {
        auto parsed = java::ParseLock(ReadFile(Join(ws, "rules/maven.lock")));
        EXPECT_TRUE(std::holds_alternative<java::Lock>(parsed));
        return std::holds_alternative<java::Lock>(parsed) ? std::get<java::Lock>(parsed) : java::Lock{};
    }
    static std::string errors(const MavenLockResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> keys(const java::Lock& l) {
        std::vector<std::string> out;
        for (const auto& [k, _] : l.entries) out.push_back(k);
        return out;
    }
};

}  // namespace

TEST_F(MavenLockTest, JAVA002_S01_TheClosureIsResolvedAndTheLockWrittenWithHashesAndEdges) {
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const java::Lock l = written();
    EXPECT_EQ(keys(l), (std::vector<std::string>{"com.example:app-lib:1.0", "com.example:json:2.0", "com.example:util:1.5"}));
    EXPECT_EQ(l.entries.at("com.example:app-lib:1.0").deps, (std::vector<std::string>{"com.example:json:2.0", "com.example:util:1.5"}));
    EXPECT_EQ(l.entries.at("com.example:json:2.0").deps, (std::vector<std::string>{"com.example:util:1.5"}));
    EXPECT_EQ(l.entries.at("com.example:util:1.5").sha256, sha256(jar(*java::ParseKey("com.example:util:1.5"))));
    EXPECT_EQ(l.input_hash, java::InputHash({"com.example:app-lib:1.0"}, {}, {}));
    for (const char* added : {"added com.example:app-lib 1.0", "added com.example:json 2.0", "added com.example:util 1.5"}) {
        EXPECT_NE(printed.find(added), std::string::npos) << printed;
    }
    EXPECT_NE(printed.find("wrote rules/maven.lock: 3 artifacts"), std::string::npos) << printed;
}

TEST_F(MavenLockTest, JAVA002_S02_AVersionWrittenInTheDefinitionWins) {
    definition("artifacts = [\"com.example:app-lib:1.0\", \"com.example:util:1.3\"]");
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const java::Lock l = written();
    EXPECT_EQ(keys(l), (std::vector<std::string>{"com.example:app-lib:1.0", "com.example:json:2.0", "com.example:util:1.3"}));
    EXPECT_EQ(l.entries.at("com.example:json:2.0").deps, (std::vector<std::string>{"com.example:util:1.3"}));
}

TEST_F(MavenLockTest, JAVA002_S03_ABomManagesAVersionLeftOutOfTheDefinition) {
    auto bom = *java::ParseCoordinate("com.example:platform-bom:4.0");
    served["/maven2/" + bom.VersionDir() + "/platform-bom-4.0.pom"] =
        "<project>\n  <groupId>com.example</groupId>\n  <artifactId>platform-bom</artifactId>\n  <version>4.0</version>\n  <packaging>pom</packaging>\n"
        "  <properties>\n    <util.version>1.4</util.version>\n  </properties>\n  <dependencyManagement>\n    <dependencies>\n      <dependency>\n"
        "        <groupId>com.example</groupId>\n        <artifactId>util</artifactId>\n        <version>${util.version}</version>\n      </dependency>\n"
        "    </dependencies>\n  </dependencyManagement>\n</project>\n";
    definition("artifacts = [\"com.example:app-lib:1.0\", \"com.example:util\"]\n  boms      = [\"com.example:platform-bom:4.0\"]");
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const java::Lock l = written();
    EXPECT_EQ(keys(l), (std::vector<std::string>{"com.example:app-lib:1.0", "com.example:json:2.0", "com.example:util:1.4"}));
}

TEST_F(MavenLockTest, JAVA002_S04_TheDefinitionsExclusionsRemoveAnArtifactFromTheWholeGraph) {
    definition("artifacts  = [\"com.example:app-lib:1.0\"]\n  exclusions = [\"com.example:util\"]");
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const java::Lock l = written();
    EXPECT_EQ(keys(l), (std::vector<std::string>{"com.example:app-lib:1.0", "com.example:json:2.0"}));
    for (const auto& [k, e] : l.entries) {
        for (const auto& d : e.deps) EXPECT_EQ(d.find("com.example:util"), std::string::npos) << k;
    }
}

TEST_F(MavenLockTest, JAVA002_S05_LockingTheSameInputsAgainGivesTheSameFile) {
    ASSERT_EQ(lock().exit_code, 0);
    const std::string first = ReadFile(Join(ws, "rules/maven.lock"));
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ReadFile(Join(ws, "rules/maven.lock")), first);
    EXPECT_NE(printed.find("rules/maven.lock is unchanged"), std::string::npos) << printed;
}

TEST_F(MavenLockTest, JAVA002_S06_AMissingArtifactNamesTheChainAndLeavesTheLockUnchanged) {
    ASSERT_EQ(lock().exit_code, 0);
    const std::string first = ReadFile(Join(ws, "rules/maven.lock"));
    served.erase("/maven2/com/example/util/1.5/util-1.5.pom");
    auto r = lock();
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    for (const char* part : {"\"jdk21\"", "com.example:util:1.5", "com.example:app-lib:1.0 > com.example:json:2.0 > com.example:util:1.5"}) {
        EXPECT_NE(e.find(part), std::string::npos) << part << "\n" << e;
    }
    EXPECT_EQ(ReadFile(Join(ws, "rules/maven.lock")), first);
}

TEST_F(MavenLockTest, JAVA002_S07_ADependencyThatIsntAJarIsAnError) {
    artifact("com.example:json:2.0", {{"com.example:util:1.5"}, {"com.example:widget:1.0", "", "aar"}});
    auto r = lock();
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("com.example:widget:1.0"), std::string::npos) << e;
    EXPECT_NE(e.find("aar"), std::string::npos) << e;
    EXPECT_FALSE(IsRegular(Join(ws, "rules/maven.lock")));
}

TEST_F(MavenLockTest, JAVA002_S08_AToolchainThatIsntAJavaToolchainWithArtifactsIsAnError) {
    auto r = lock({"gcc"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"gcc\""), std::string::npos) << errors(r);
    EXPECT_FALSE(IsRegular(Join(ws, "rules/maven.lock")));
}

TEST_F(MavenLockTest, JAVA002_ParentsPropertiesRangesAndRelocations) {
    // A parent whose property gives the version; a dependency with a
    // range, resolved by maven-metadata.xml; a relocated artifact.
    served["/maven2/com/example/parent/1/parent-1.pom"] =
        "<project>\n  <groupId>com.example</groupId>\n  <artifactId>parent</artifactId>\n  <version>1</version>\n"
        "  <properties>\n    <json.version>2.0</json.version>\n  </properties>\n</project>\n";
    served["/maven2/com/example/child/1.0/child-1.0.pom"] =
        "<project>\n  <parent>\n    <groupId>com.example</groupId>\n    <artifactId>parent</artifactId>\n    <version>1</version>\n  </parent>\n"
        "  <artifactId>child</artifactId>\n  <version>1.0</version>\n  <dependencies>\n"
        "    <dependency><groupId>com.example</groupId><artifactId>json</artifactId><version>${json.version}</version></dependency>\n"
        "    <dependency><groupId>com.example</groupId><artifactId>ranged</artifactId><version>[1.0,2.0)</version></dependency>\n"
        "    <dependency><groupId>com.example</groupId><artifactId>old-name</artifactId><version>1.0</version></dependency>\n"
        "    <dependency><groupId>com.example</groupId><artifactId>opt</artifactId><version>1.0</version><optional>true</optional></dependency>\n"
        "  </dependencies>\n</project>\n";
    served["/maven2/com/example/child/1.0/child-1.0.jar"] = "child";
    served["/maven2/com/example/ranged/maven-metadata.xml"] =
        "<metadata><versioning><versions><version>0.9</version><version>1.1</version><version>1.7</version><version>2.0</version></versions></versioning></metadata>\n";
    artifact("com.example:ranged:1.7", {});
    served["/maven2/com/example/old-name/1.0/old-name-1.0.pom"] =
        "<project>\n  <groupId>com.example</groupId>\n  <artifactId>old-name</artifactId>\n  <version>1.0</version>\n"
        "  <distributionManagement>\n    <relocation>\n      <artifactId>new-name</artifactId>\n    </relocation>\n  </distributionManagement>\n</project>\n";
    artifact("com.example:new-name:1.0", {});
    definition("artifacts = [\"com.example:child:1.0\"]");
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const java::Lock l = written();
    EXPECT_EQ(keys(l), (std::vector<std::string>{"com.example:child:1.0", "com.example:json:2.0", "com.example:new-name:1.0", "com.example:ranged:1.7",
                                                 "com.example:util:1.5"}));
    EXPECT_EQ(l.entries.at("com.example:child:1.0").deps,
              (std::vector<std::string>{"com.example:json:2.0", "com.example:new-name:1.0", "com.example:ranged:1.7"}));
    // An undefined property names the POM and the property.
    served["/maven2/com/example/parent/1/parent-1.pom"] =
        "<project>\n  <groupId>com.example</groupId>\n  <artifactId>parent</artifactId>\n  <version>1</version>\n</project>\n";
    auto bad = lock();
    EXPECT_EQ(bad.exit_code, 1);
    EXPECT_NE(errors(bad).find("${json.version}"), std::string::npos) << errors(bad);
    EXPECT_NE(errors(bad).find("com.example:child:1.0"), std::string::npos) << errors(bad);
}

// ---- DOWNLOAD-003: a private Maven repository

// Resolving sends the repository host's credential with every request:
// POMs and jars (rule 2).
TEST_F(MavenLockTest, DOWNLOAD003_ThePrivateRepositoryIsResolvedWithItsCredential) {
    const std::string value = "s3cr3t-lock";
    credential("basic", value);
    requiredAuth = "Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view("ci:" + value))).str();
    auto r = lock();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::vector<std::string> auths;
    {
        std::lock_guard l(mu);
        auths = authorizations;
    }
    ASSERT_FALSE(auths.empty());
    for (const auto& a : auths) EXPECT_EQ(a, requiredAuth);
    EXPECT_EQ(keys(written()).size(), 3u);
    EXPECT_EQ(printed.find(value), std::string::npos) << printed;
    EXPECT_EQ(ReadFile(Join(ws, "rules/maven.lock")).find(value), std::string::npos);
}

// Without an entry for the host, a refusal says to add one; the lock is
// left as it was (rule 5).
TEST_F(MavenLockTest, DOWNLOAD003_ARefusalWithoutACredentialSaysToAddOne) {
    requiredAuth = "Bearer x";
    auto r = lock();
    EXPECT_EQ(r.exit_code, 1);
    const std::string host = server->URL.str().substr(std::string("https://").size());
    const std::string e = errors(r);
    for (const std::string& s : {host, std::string("401"), std::string("add an entry for the host to the credentials block")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(IsRegular(Join(ws, "rules/maven.lock")));
}

// A 403 names the credential sent, never its value (rules 5 and 6).
TEST_F(MavenLockTest, DOWNLOAD003_AForbiddenRequestNamesTheCredentialButNotItsValue) {
    const std::string value = "wr0ng-lock-token";
    credential("bearer", value);
    requiredAuth = "Bearer right";
    refusal = 403;
    auto r = lock();
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    for (const char* s : {"403", "bearer", "maven_token"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(e.find(value), std::string::npos) << e;
    EXPECT_EQ(printed.find(value), std::string::npos) << printed;
}
