// End-to-end tests of the node toolchain and the npm rules (NODE-001 to
// NODE-003), and of the credentials of npm.packages (DOWNLOAD-003), through
// the build session on real workspaces with the node and npm on PATH. The
// npm registry is implemented in the test program (HTTPS with a test
// certificate, through a transport that trusts it), never the internet: it
// serves package tarballs the tests make. The Vitest scenario serves the
// tarballs of Vitest's packages that shell.nix fetches by their hashes
// (JOLT_TEST_NODE_VITEST), and skips without them.
#include "engine/session.hpp"
#include "node/npm.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// A package tarball as npm packs it: its files below package/.
std::string tgz(const std::vector<std::pair<std::string, std::string>>& files) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    for (const auto& [name, text] : files) {
        tar::Header h;
        h.Name = gopp::string("package/" + name);
        h.Typeflag = tar::TypeReg;
        h.Mode = 0644;
        h.Size = static_cast<gopp::int64>(text.size());
        EXPECT_FALSE(tw->WriteHeader(h));
        EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

const std::string leftPadJs = "module.exports = function leftPad(s, n, c) { s = String(s); while (s.length < n) s = (c || ' ') + s; return s; };\n";

class NodeTest : public ::testing::Test {
protected:
    static inline std::string skip;

    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    // DOWNLOAD-003: what the registry requires in Authorization (nothing if
    // empty), and what it received.
    std::string requiredAuth;
    std::vector<std::string> authorizations;
    std::optional<std::string> clientConf;
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;
    std::optional<std::string> registry;  // npm_config_registry; the server's URL if unset

    static void SetUpTestSuite() {
        if (auto why = jolt::sandbox::Unavailable()) {
            skip = *why;
            return;
        }
        if (!OnPath("node") || !OnPath("npm")) skip = "no node and npm on PATH";
    }

    void SetUp() override {
        if (!skip.empty()) GTEST_SKIP() << skip;
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
                requested.push_back(r.URL.Path.str());
                authorizations.push_back(r.Header.Get("Authorization").str());
                if (!requiredAuth.empty() && r.Header.Get("Authorization").str() != requiredAuth) {
                    w.WriteHeader(401);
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
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "node-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        workspace(true);
        // left-pad 1.3.0, as the registry serves it.
        serve("left-pad", "1.3.0", tgz({{"package.json", R"({"name": "left-pad", "version": "1.3.0", "main": "index.js"})"}, {"index.js", leftPadJs}}));
        // The task web of the scenarios: a build script that writes
        // dist/app.js from src/main.js with left-pad.
        package(R"("build": "node build.js")", {{"left-pad", "1.3.0"}});
        write("web/build.js", R"(const fs = require('fs');
const leftPad = require('left-pad');
fs.mkdirSync('dist', { recursive: true });
fs.writeFileSync('dist/app.js', '// ' + leftPad('app', 6, '.') + '\n' + fs.readFileSync('src/main.js', 'utf8'));
)");
        write("web/src/main.js", "console.log('hello');\n");
        task("  use rule.npm.run {\n    script  = \"build\"\n    outputs = [\"dist/\"]\n  }\n");
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void workspace(bool node) {
        write("jolt.workspace", std::format(R"(workspace {{
  default_config = linux-amd64
}}
config linux-amd64 {{
  os        = "linux"
  arch      = "amd64"
  toolchain = {}
}}
)",
                                            node ? "[\"gcc\", \"node\"]" : "\"gcc\""));
    }
    void task(const std::string& body, const std::string& name = "web") { write("web/jolt.build", "task " + name + " {\n" + body + "}\n"); }
    // A tarball of the registry, at the path npm's registry has it.
    void serve(const std::string& name, const std::string& version, const std::string& data) {
        std::lock_guard lock(mu);
        served[std::format("/{}/-/{}-{}.tgz", name, name, version)] = data;
        tarballs[name + "@" + version] = data;
    }
    std::map<std::string, std::string> tarballs;
    static std::string integrity(const std::string& data) { return "sha512-" + jolt::node::Sha512Base64(data); }
    // web/package.json with scripts and dependencies, and its lock with
    // their integrity as the registry serves them; more entries of the
    // lock's packages, if given.
    void package(const std::string& scripts, const std::vector<std::pair<std::string, std::string>>& deps, const std::string& more = {},
                 const std::string& extra = {}) {
        std::string d, entries;
        for (const auto& [n, v] : deps) {
            d += std::format("{}\"{}\": \"{}\"", d.empty() ? "" : ", ", n, v);
            entries += std::format(",\n    \"node_modules/{}\": {{\"version\": \"{}\", \"resolved\": \"https://registry.npmjs.org/{}/-/{}-{}.tgz\", "
                                   "\"integrity\": \"{}\"{}}}",
                                   n, v, n, n, v, integrity(tarballs.at(n + "@" + v)), n == "builder" ? ", \"hasInstallScript\": true" : "");
        }
        write("web/package.json", std::format("{{\"name\": \"web\", \"version\": \"1.0.0\", \"scripts\": {{{}}}, \"dependencies\": {{{}}}{}}}\n", scripts, d, extra));
        write("web/package-lock.json",
              std::format("{{\n  \"name\": \"web\",\n  \"version\": \"1.0.0\",\n  \"lockfileVersion\": 3,\n  \"requires\": true,\n  \"packages\": {{\n"
                          "    \"\": {{\"name\": \"web\", \"version\": \"1.0.0\", \"dependencies\": {{{}}}{}}}{}{}\n  }}\n}}\n",
                          d, extra, entries, more));
    }
    SessionOptions options() {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.npm_registry = registry.value_or(server->URL.str() + "/");
        if (clientConf) {
            WriteFile(Join(base, "client.conf"), *clientConf);
            o.client_config = Join(base, "client.conf");
        }
        if (environment) {
            o.environment = environment;
            o.machine_file = Join(base, "machine.conf");
        }
        return o;
    }
    // DOWNLOAD-003: client.conf's credentials entry of kind for the
    // registry's host, whose secret npm_token is value.
    void credential(const std::string& kind, const std::string& value) {
        const std::string host = server->URL.str().substr(std::string("https://").size());
        clientConf = "credentials {\n  \"" + host + "\" {\n    kind   = \"" + kind + "\"\n    secret = \"npm_token\"\n  }\n}\n";
        WriteFile(Join(base, "machine.conf"), "");
        environment.emplace();
        for (const auto& kv : gopp::os::Environ()) {
            std::string e = kv.str();
            auto eq = e.find('=');
            if (eq == std::string::npos || e.starts_with("JOLT_SECRET_")) continue;
            environment->emplace_back(e.substr(0, eq), e.substr(eq + 1));
        }
        environment->emplace_back("JOLT_SECRET_NPM_TOKEN", value);
    }
    SessionResult run(std::vector<std::string> requests, bool force = false) {
        printed.clear();
        {
            std::lock_guard lock(mu);
            requested.clear();
        }
        SessionOptions o = options();
        o.requests = std::move(requests);
        o.force = force;
        return RunSession(o);
    }
    std::vector<std::string> requests() {
        std::lock_guard lock(mu);
        return requested;
    }
    std::vector<std::string> sentAuthorizations() {
        std::lock_guard lock(mu);
        return authorizations;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static void expectAll(const std::string& text, const std::vector<std::string>& parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
    // Whether a job of the kind ran rather than being found in the cache.
    static bool ran(const SessionResult& r, const std::string& kind) {
        return std::any_of(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == "job" && j.name.find(" " + kind) != std::string::npos; });
    }
    static std::string fingerprint(const SessionResult& r, const std::string& kind) {
        for (const auto& i : r.instances) {
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                if (i.jobs[k].kind == kind) return i.fingerprints[k];
            }
        }
        return {};
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64", rel); }

    // The tests of NODE-003: test/parse.test.js with "parse empty" and
    // "parse nested", run by node --test.
    void nodeTests(bool nestedFails, const std::string& body) {
        package(R"("test": "node --test")", {{"left-pad", "1.3.0"}});
        write("web/test/parse.test.js", std::format(R"(const test = require('node:test');
const assert = require('node:assert');
const leftPad = require('left-pad');
test('parse empty', () => {{ assert.strictEqual(leftPad('', 2, 'x'), 'xx'); }});
test('parse nested', () => {{ assert.strictEqual(1, {}); }});
)",
                                                    nestedFails ? 2 : 1));
        task(body, "web.tests");
    }
};

}  // namespace

// ---- NODE-001

TEST_F(NodeTest, NODE001_S01_TheDependenciesAreFetchedByJoltAndInstalledWithoutNetwork) {
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto req = requests();
    EXPECT_NE(std::find(req.begin(), req.end(), "/left-pad/-/left-pad-1.3.0.tgz"), req.end());
    EXPECT_TRUE(ran(r, "npm.packages"));
    EXPECT_TRUE(ran(r, "npm.install"));
    // The build script found left-pad.
    ASSERT_TRUE(IsRegular(out("web/files/dist/app.js"))) << printed;
    EXPECT_NE(ReadFile(out("web/files/dist/app.js")).find("// ...app"), std::string::npos);
    // npm.install ran npm ci --offline --ignore-scripts.
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind != "npm.install") continue;
            std::string args;
            for (const auto& a : j.run) args += a.Plain() + " ";
            EXPECT_EQ(args.find("--scripts"), std::string::npos) << args;
        }
    }
}

TEST_F(NodeTest, NODE001_S02_AnUnchangedLockFileIsFoundInTheCache) {
    ASSERT_EQ(run({"web"}).exit_code, 0) << printed;
    write("web/src/main.js", "console.log('changed');\n");
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ran(r, "npm.packages"));
    EXPECT_FALSE(ran(r, "npm.install"));
    EXPECT_TRUE(ran(r, "npm.run"));
    EXPECT_TRUE(requests().empty());
    EXPECT_NE(ReadFile(out("web/files/dist/app.js")).find("changed"), std::string::npos);
}

TEST_F(NodeTest, NODE001_S03_ATamperedTarballFailsTheFetch) {
    const std::string pinned = integrity(tarballs.at("left-pad@1.3.0"));
    const std::string other = tgz({{"package.json", R"({"name": "left-pad", "version": "1.3.0"})"}, {"index.js", "module.exports = 1;\n"}});
    {
        std::lock_guard lock(mu);
        served["/left-pad/-/left-pad-1.3.0.tgz"] = other;
    }
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.packages", "left-pad", "1.3.0", pinned, integrity(other)});
    EXPECT_FALSE(Exists(out("web/packages")));
    // Nothing was stored: the right tarball is fetched again.
    {
        std::lock_guard lock(mu);
        served["/left-pad/-/left-pad-1.3.0.tgz"] = tarballs.at("left-pad@1.3.0");
    }
    auto again = run({"web"});
    EXPECT_EQ(again.exit_code, 0) << errors(again);
    EXPECT_TRUE(ran(again, "npm.packages"));
}

TEST_F(NodeTest, NODE001_S04_TheRegistryComesFromNpmConfigRegistry) {
    // The client's registry, the test server, in place of
    // https://npm.example.com/ (Unit_PlanMapsPublicRegistry maps that one):
    // the lock's registry.npmjs.org URL is fetched from it under the same
    // path, and its URL is in the fingerprint.
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto req = requests();
    EXPECT_NE(std::find(req.begin(), req.end(), "/left-pad/-/left-pad-1.3.0.tgz"), req.end());
    const std::string fp = fingerprint(r, "npm.packages");
    ASSERT_FALSE(fp.empty());
    registry = server->URL.str() + "/mirror/";
    {
        std::lock_guard lock(mu);
        served["/mirror/left-pad/-/left-pad-1.3.0.tgz"] = tarballs.at("left-pad@1.3.0");
    }
    auto mirrored = run({"web"});
    ASSERT_EQ(mirrored.exit_code, 0) << errors(mirrored);
    req = requests();
    EXPECT_NE(std::find(req.begin(), req.end(), "/mirror/left-pad/-/left-pad-1.3.0.tgz"), req.end());
    EXPECT_NE(fingerprint(mirrored, "npm.packages"), fp);
}

TEST_F(NodeTest, NODE001_S05_ARegistryWithoutHttpsIsRefused) {
    registry = "http://npm.example.com/";
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.packages", "npm_config_registry", "http://npm.example.com/"});
    EXPECT_TRUE(requests().empty());
}

TEST_F(NodeTest, NODE001_S06_OnlyPackageLockJsonIsSupported) {
    RemoveAll(Join(ws, "web/package-lock.json"));
    write("web/yarn.lock", "# yarn lockfile v1\n");
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.packages", "yarn.lock", "only package-lock.json is supported"});
}

TEST_F(NodeTest, NODE001_S07_InstallScriptsRunOnlyWhenTurnedOn) {
    serve("builder", "1.0.0",
          tgz({{"package.json", R"({"name": "builder", "version": "1.0.0", "scripts": {"postinstall": "node -e \"require('fs').writeFileSync('built.txt', 'yes')\""}})"},
               {"index.js", "module.exports = require('fs').existsSync(__dirname + '/built.txt');\n"}}));
    package(R"("build": "node build.js")", {{"left-pad", "1.3.0"}, {"builder", "1.0.0"}});
    write("web/build.js", R"(const fs = require('fs');
fs.mkdirSync('dist', { recursive: true });
fs.writeFileSync('dist/app.js', 'built: ' + require('builder') + '\n');
)");
    auto off = run({"web"});
    ASSERT_EQ(off.exit_code, 0) << errors(off) << printed;
    EXPECT_EQ(ReadFile(out("web/files/dist/app.js")), "built: false\n");
    task("  use rule.npm.run {\n    script          = \"build\"\n    outputs         = [\"dist/\"]\n    install_scripts = true\n  }\n");
    auto on = run({"web"});
    ASSERT_EQ(on.exit_code, 0) << errors(on) << printed;
    EXPECT_TRUE(ran(on, "npm.install"));
    EXPECT_FALSE(ran(on, "npm.packages"));
    EXPECT_EQ(ReadFile(out("web/files/dist/app.js")), "built: true\n");
}

TEST_F(NodeTest, NODE001_S08_AConfigurationWithoutANodeToolchainIsAnError) {
    workspace(false);
    auto r = run({"web"});
    EXPECT_NE(r.exit_code, 0);
    expectAll(errors(r), {"\"web\"", "rule.npm.run", "\"linux-amd64\"", "names no node toolchain"});
    EXPECT_TRUE(requests().empty());
}

TEST_F(NodeTest, NODE001_Rule2_ANodeToolchainFromATask) {
    // The task nodetc's rule.tree lays out copies of the machine's node and
    // npm's package directory, which it exports as the toolchain.
    write("rules/node.rules", "toolchain mynode : node {\n  task = nodetc\n}\n");
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64
  rules          = "rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "mynode"]
}
)");
    write("nodetc/jolt.build", "task nodetc {\n  use rule.tree {\n    files = { \".\" = \"files\" }\n  }\n\n  export toolchain {\n"
                               "    kind = \"node\"\n    node = \"tree/bin/node\"\n    npm  = \"tree/npm\"\n  }\n}\n");
    const std::string node = Canonical(*OnPath("node"));
    const std::string npmDir = Dir(Dir(Canonical(*OnPath("npm"))));
    ASSERT_TRUE(IsRegular(Join(npmDir, "package.json"))) << npmDir;
    MkdirAll(Join(ws, "nodetc/files/bin"));
    ASSERT_TRUE(CopyFile(node, Join(ws, "nodetc/files/bin/node")));
    Chmod(Join(ws, "nodetc/files/bin/node"), 0755);
    for (const auto& rel : WalkTree(npmDir)) {
        const std::string from = Join(npmDir, rel);
        if (IsSymlink(from)) {
            MkdirAll(Dir(Join(ws, "nodetc/files/npm", rel)));
            Symlink(Readlink(from), Join(ws, "nodetc/files/npm", rel));
        } else if (IsRegular(from)) {
            MkdirAll(Dir(Join(ws, "nodetc/files/npm", rel)));
            ASSERT_TRUE(CopyFile(from, Join(ws, "nodetc/files/npm", rel))) << rel;
            if (IsExecutable(from)) Chmod(Join(ws, "nodetc/files/npm", rel), 0755);
        }
    }
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    bool fromTask = false;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind == "npm.install" && j.fields.contains("jolt.node")) fromTask = true;
        }
    }
    EXPECT_TRUE(fromTask);
    EXPECT_TRUE(IsRegular(out("web/files/dist/app.js")));
    // The toolchain's identity is its producing job's: a change to the
    // task's npm runs the npm jobs again.
    const std::string fp = fingerprint(r, "npm.install");
    WriteFile(Join(ws, "nodetc/files/npm/extra.txt"), "x\n");
    auto again = run({"web"});
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    EXPECT_NE(fingerprint(again, "npm.install"), fp);
}

// ---- NODE-002

TEST_F(NodeTest, NODE002_S01_TheScriptRunsAndItsOutputsArePublished) {
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, "npm.run"));
    EXPECT_TRUE(IsRegular(out("web/files/dist/app.js")));
}

TEST_F(NodeTest, NODE002_S02_AnUnchangedPackageIsFoundInTheCache) {
    ASSERT_EQ(run({"web"}).exit_code, 0) << printed;
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(ran(r, "npm.run"));
}

TEST_F(NodeTest, NODE002_S03_AChangedSourceRunsTheScriptAgain) {
    auto first = run({"web"});
    ASSERT_EQ(first.exit_code, 0) << printed;
    write("web/src/main.js", "console.log('again');\n");
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(ran(r, "npm.run"));
    EXPECT_FALSE(ran(r, "npm.install"));
    EXPECT_NE(fingerprint(r, "npm.run"), fingerprint(first, "npm.run"));
    EXPECT_EQ(fingerprint(r, "npm.install"), fingerprint(first, "npm.install"));
}

TEST_F(NodeTest, NODE002_S04_AFailingScriptFailsTheJobWithItsOutput) {
    write("web/build.js", "console.log('syntax error in src/main.js');\nprocess.exit(2);\n");
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.run", "\"build\"", "code 2"});
    expectAll(printed, {"syntax error in src/main.js"});
}

TEST_F(NodeTest, NODE002_S05_AMissingOutputFailsTheJob) {
    write("web/build.js", "require('fs').mkdirSync('dist', { recursive: true });\n");
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.run", "dist/"});
}

TEST_F(NodeTest, NODE002_Rule3_AMissingScriptNamesTheScriptsPackageJsonHas) {
    task("  use rule.npm.run {\n    script  = \"bundle\"\n    outputs = [\"dist/\"]\n  }\n");
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"\"bundle\"", "\"build\""});
}

TEST_F(NodeTest, NODE002_Rule4_FilesAreProvidedToLaterUseLines) {
    // A later use line reads the provided files through the result.
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64
  rules          = "rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "node"]
}
)");
    write("rules/list.rules", R"(host sh

rule list {
  param files: list<path>
  use host.sh
  job {
    inputs  = files
    outputs = ["list.txt"]
    run     = ["${host.sh}", "-c", "for f; do echo \"$f\"; done > ${out}/list.txt", "sh"] + files
  }
  export listing { files = outputs(".txt") }
}
)");
    task("  b = use rule.npm.run {\n    script  = \"build\"\n    outputs = [\"dist/\"]\n  }\n  use rule.list {\n    files = b.files\n  }\n");
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string list = out("web/listing/list.txt");
    ASSERT_TRUE(IsRegular(list)) << printed;
    EXPECT_NE(ReadFile(list).find("dist"), std::string::npos) << ReadFile(list);
}

// ---- NODE-003

TEST_F(NodeTest, NODE003_S01_TheTestsRunAndTheirReportIsPublished) {
    nodeTests(false, "  use rule.npm.test {\n    use preset.npm.node_test\n  }\n");
    auto r = run({"web.tests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string report = out("web.tests/report/web.tests.xml");
    ASSERT_TRUE(IsRegular(report)) << printed;
    expectAll(ReadFile(report), {"parse empty", "parse nested"});
    // The command: npm run test -- with the preset's arguments, the report's
    // path in place of ${junit}.
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind != "npm.test") continue;
            std::string args;
            for (const auto& a : j.run) args += a.Plain() + " ";
            expectAll(args, {"--script=test", "-- --test-reporter=junit --test-reporter-destination="});
        }
    }
}

TEST_F(NodeTest, NODE003_S02_AFailedTestIsNamedAndItsReportReachesTheJunitSessionArtifact) {
    nodeTests(true, "  use rule.npm.test {\n    use preset.npm.node_test\n  }\n");
    auto r = run({"web.tests"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"web.tests", "parse nested"});
    const std::string junit = out("web.tests/junit/web.tests.xml");
    ASSERT_TRUE(IsRegular(junit)) << printed;
    expectAll(ReadFile(junit), {"parse nested", "<failure"});
}

TEST_F(NodeTest, NODE003_S03_APassingRunIsFoundInTheCache) {
    nodeTests(false, "  use rule.npm.test {\n    use preset.npm.node_test\n  }\n");
    ASSERT_EQ(run({"web.tests"}).exit_code, 0) << printed;
    auto r = run({"web.tests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(ran(r, "npm.test"));
    auto forced = run({"web.tests"}, true);
    EXPECT_TRUE(ran(forced, "npm.test"));
}

TEST_F(NodeTest, NODE003_S04_AFrameworkThatWritesNoReportIsAnErrorThatSaysHowToFixIt) {
    nodeTests(false, "  use rule.npm.test\n");
    auto r = run({"web.tests"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.test", "npm/all.report", "must be told to write its JUnit report there"});
}

TEST_F(NodeTest, NODE003_S05_TheVitestPresetNeedsNoChangeToThePackage) {
    const std::string dir(gopp::os::Getenv("JOLT_TEST_NODE_VITEST").view());
    if (dir.empty() || !IsRegular(Join(dir, "package-lock.json"))) GTEST_SKIP() << "JOLT_TEST_NODE_VITEST isn't set: run inside nix-shell";
    // The registry serves the tarballs of the fixture's lock, by the path
    // of their resolved URL.
    const std::string lock = ReadFile(Join(dir, "package-lock.json"));
    for (const auto& rel : WalkTree(Join(dir, "tarballs"))) {
        // tarballs/<path below the registry>, as the lock's resolved URLs have it.
        std::lock_guard l(mu);
        served["/" + rel] = ReadFile(Join(dir, "tarballs", rel));
    }
    const std::string pj = ReadFile(Join(dir, "package.json"));
    write("web/package.json", pj);
    write("web/package-lock.json", lock);
    write("web/sum.js", "export function sum(a, b) { return a + b; }\n");
    write("web/sum.test.js", "import { test, expect } from 'vitest';\nimport { sum } from './sum.js';\ntest('sum adds', () => { expect(sum(1, 2)).toBe(3); });\n");
    task("  use rule.npm.test {\n    use preset.npm.vitest\n  }\n", "web.tests");
    auto r = run({"web.tests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectAll(ReadFile(out("web.tests/report/web.tests.xml")), {"sum adds"});
    EXPECT_EQ(ReadFile(Join(ws, "web/package.json")), pj);
}

TEST_F(NodeTest, NODE003_S06_EachWorkspacesTestsRunInAJobOfTheirOwn) {
    package(R"("test": "node --test")", {{"left-pad", "1.3.0"}},
            ",\n    \"packages/ui\": {\"name\": \"ui\", \"version\": \"1.0.0\"},\n    \"node_modules/ui\": {\"resolved\": \"packages/ui\", \"link\": true},\n"
            "    \"packages/api\": {\"name\": \"api\", \"version\": \"1.0.0\"},\n    \"node_modules/api\": {\"resolved\": \"packages/api\", \"link\": true}",
            R"(, "workspaces": ["packages/ui", "packages/api"])");
    for (const std::string w : {"ui", "api"}) {
        write("web/packages/" + w + "/package.json", std::format(R"({{"name": "{}", "version": "1.0.0", "scripts": {{"test": "node --test"}}}})", w));
        write("web/packages/" + w + "/test/" + w + ".test.js",
              std::format("const test = require('node:test');\nconst assert = require('node:assert');\n"
                          "test('{} works', () => {{ assert.strictEqual(require('left-pad')('a', 2), '{}'); }});\n",
                          w, w == "ui" ? "xx" : " a"));
    }
    task("  use rule.npm.test {\n    use preset.npm.node_test\n    workspaces = [\"packages/ui\", \"packages/api\"]\n  }\n", "web.tests");
    auto r = run({"web.tests"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::size_t tests = 0;
    for (const auto& j : r.jobs) tests += j.kind == "job" && j.name.find(" npm.test") != std::string::npos;
    EXPECT_EQ(tests, 2u) << printed;
    expectAll(errors(r), {"packages/ui", "ui works"});
    const std::string junit = out("web.tests/junit/web.tests.xml");
    ASSERT_TRUE(IsRegular(junit)) << printed;
    expectAll(ReadFile(junit), {"ui works", "api works"});
}

TEST_F(NodeTest, NODE003_S07_JoltJunitTellsACustomScriptWhereToWrite) {
    package(R"("test": "node scripts/run-tests.js")", {{"left-pad", "1.3.0"}});
    write("web/scripts/run-tests.js", R"(require('fs').writeFileSync(process.env.JOLT_JUNIT,
  '<testsuites><testsuite name="custom" tests="1"><testcase name="custom works" classname="custom"/></testsuite></testsuites>\n');
)");
    task("  use rule.npm.test\n", "web.tests");
    auto r = run({"web.tests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectAll(ReadFile(out("web.tests/report/web.tests.xml")), {"custom works"});
}

// ---- DOWNLOAD-003

TEST_F(NodeTest, DOWNLOAD003_S01_NpmPackagesSendTheRegistrysBearerToken) {
    requiredAuth = "Bearer s3cr3t-npm";
    credential("bearer", "s3cr3t-npm");
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto sent = sentAuthorizations();
    EXPECT_NE(std::find(sent.begin(), sent.end(), "Bearer s3cr3t-npm"), sent.end());
    // Never in the output or the fingerprint's influences.
    EXPECT_EQ(printed.find("s3cr3t-npm"), std::string::npos);
}

TEST_F(NodeTest, DOWNLOAD003_ARefusedTarballSaysToAddACredential) {
    requiredAuth = "Bearer s3cr3t-npm";
    auto r = run({"web"});
    EXPECT_EQ(r.exit_code, 1);
    expectAll(errors(r), {"npm.packages", "left-pad", "401"});
}
