// End-to-end tests of the primitive go.modules (GO-003): builds whose job
// fetches the modules of a go.sum from a module proxy implemented in the
// test program (HTTPS with a test certificate, through a transport that
// trusts it), not from the internet. rule.go.executable and rule.go.test
// (GO-001, GO-002) aren't built yet, so a workspace rule declares the job;
// where go is on PATH, go build reads the module cache it writes with the
// network off, as a go.build job will.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// example.com/greet stands in for github.com/google/uuid of the scenarios;
// its h1: hashes depend on its path and files, and go computed them (go mod download -json).
const std::string greetMod = "module example.com/greet\n\ngo 1.21\n";
const std::string greetGo = "package greet\n\nfunc Hello() string { return \"hello\" }\n";
const char* zipHash = "h1:Cyzl74wJDK4aATZ9tluRCV2ZXyC/qhACOz5SB42oGQc=";
const char* modHash = "h1:rcTgdhGf2dvXrNywJG0jkV+0342RC7PiKN0YX33Ej6Y=";

std::string zipOf(const std::vector<std::pair<std::string, std::string>>& files) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto w = gopp::make_ptr<gopp::zip::Writer>(buf);
    for (const auto& [name, text] : files) {
        auto [fw, err] = w->Create(name);
        EXPECT_FALSE(err);
        EXPECT_FALSE(gopp::io::WriteString(*fw, text).second);
    }
    EXPECT_FALSE(w->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// The go on PATH, if there is one.
std::optional<std::string> goOnPath() {
    std::string p(gopp::os::Getenv("PATH").view());
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t c = p.find(':', k);
        std::string dir = p.substr(k, c == std::string::npos ? std::string::npos : c - k);
        if (!dir.empty() && IsRegular(Join(dir, "go")) && jolt::testing::IsExecutable(Join(dir, "go"))) return Join(dir, "go");
        if (c == std::string::npos) break;
        k = c + 1;
    }
    return std::nullopt;
}

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// A workspace rule that declares the go.modules job of a module and
// exports its module cache as the artifact modules (GO-003).
const char* rulesText = R"(rule gomods {
  param module: path

  job go.modules {
    module = module
  }

  export modules {
    dir: path = outputs("modcache/")[0]
  }
}
)";

class GoModulesTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    std::string goproxy;  // the client's GOPROXY; the server's URL if empty

    void SetUp() override {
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
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "gomodules-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspaceText);
        write("build/rules/gomods.rules", rulesText);
        served["/example.com/greet/@v/v1.0.0.zip"] =
            zipOf({{"example.com/greet@v1.0.0/go.mod", greetMod}, {"example.com/greet@v1.0.0/greet.go", greetGo}});
        served["/example.com/greet/@v/v1.0.0.mod"] = greetMod;
        write("svc/jolt.build", "task svc {\n  use rule.gomods { module = \".\" }\n}\n");
        write("svc/go.mod", "module example.com/svc\n\ngo 1.21\n\nrequire example.com/greet v1.0.0\n");
        write("svc/go.sum", std::format("example.com/greet v1.0.0 {}\nexample.com/greet v1.0.0/go.mod {}\n", zipHash, modHash));
        write("svc/main.go", "package main\n\nimport \"example.com/greet\"\n\nfunc main() { println(greet.Hello()) }\n");
    }
    void TearDown() override {
        server->Close();
        if (!base.empty()) {
            // The module cache is read-only, as go makes it.
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.goproxy = goproxy.empty() ? server->URL.str() + "/" : goproxy;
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
    static std::size_t executed(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job";
        return n;
    }
    std::string modcache() const { return Join(ws, ".jolt/out/linux-amd64-gcc/svc/modules/modcache"); }
};

}  // namespace

TEST_F(GoModulesTest, GO003_S01_TheModulesOfGoModAreFetchedAndCheckedAgainstGoSum) {
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // One go.modules job fetches the zip and the go.mod from the proxy.
    EXPECT_EQ(requests(), (std::vector<std::string>{"/example.com/greet/@v/v1.0.0.zip", "/example.com/greet/@v/v1.0.0.mod"}));
    EXPECT_NE(printed.find("succeeded svc@linux-amd64-gcc go.modules svc"), std::string::npos) << printed;
    // The module cache in the layout of GOMODCACHE.
    const std::string dl = Join(modcache(), "cache/download/example.com/greet/@v");
    EXPECT_EQ(readFile(Join(dl, "v1.0.0.mod")), greetMod);
    EXPECT_EQ(readFile(Join(dl, "v1.0.0.ziphash")), zipHash);
    EXPECT_TRUE(Exists(Join(dl, "v1.0.0.zip")));
    EXPECT_EQ(readFile(Join(modcache(), "example.com/greet@v1.0.0/greet.go")), greetGo);

    // go build reads it with the network off (GO-001's go.build job).
    auto go = goOnPath();
    if (!go) GTEST_SKIP() << "no go on PATH: go build isn't tried on the module cache (GO-001)";
    const std::string tmp = Join(base, "gotmp");
    MkdirAll(Join(tmp, "home"));
    // go build -trimpath -o <tmp>/svc ., in svc, with this environment and
    // these variables.
    auto build = gopp::os::exec::Command(*go, "build", "-trimpath", "-o", Join(tmp, "svc"), ".");
    build->Dir = Join(ws, "svc");
    build->Env = gopp::os::Environ();
    for (std::string v : {"HOME=" + Join(tmp, "home"), "GOCACHE=" + Join(tmp, "gocache"), "GOPATH=" + Join(tmp, "gopath"), "GOMODCACHE=" + modcache(),
                          std::string("GOFLAGS=-mod=mod"), std::string("GOPROXY=off"), std::string("GOSUMDB=off"), std::string("GOTOOLCHAIN=local"),
                          std::string("CGO_ENABLED=0")}) {
        build->Env = gopp::append(build->Env, gopp::string(v));
    }
    auto [out, err] = build->CombinedOutput();
    ASSERT_FALSE(err) << gopp::asStringView(out);
    auto [ran, rerr] = gopp::os::exec::Command(Join(tmp, "svc"))->CombinedOutput();
    EXPECT_EQ(gopp::asStringView(ran), "hello\n");
}

TEST_F(GoModulesTest, GO003_S02_ModulesAreFoundInTheCacheWhileGoSumIsUnchanged) {
    ASSERT_EQ(run({"svc"}).exit_code, 0) << printed;
    std::size_t before = requests().size();
    write("svc/main.go", "package main\n\nfunc main() {}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    EXPECT_EQ(requests().size(), before);
    // A change of go.sum fetches again.
    write("svc/go.sum", readFile(Join(ws, "svc/go.sum")) + "\n");
    ASSERT_EQ(run({"svc"}).exit_code, 0) << printed;
    EXPECT_GT(requests().size(), before);
}

TEST_F(GoModulesTest, GO003_S03_AModuleThatDoesntMatchGoSumFailsTheJob) {
    std::string other = zipOf({{"example.com/greet@v1.0.0/go.mod", greetMod}, {"example.com/greet@v1.0.0/greet.go", "package greet\n"}});
    served["/example.com/greet/@v/v1.0.0.zip"] = other;
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("svc@linux-amd64-gcc go.modules svc"), std::string("example.com/greet v1.0.0"), std::string(zipHash)}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    // The hash of what the proxy served.
    EXPECT_NE(e.find("has the hash h1:"), std::string::npos) << e;
    EXPECT_FALSE(Exists(modcache()));
}

TEST_F(GoModulesTest, GO003_S04_AModuleMissingFromGoSumIsAnError) {
    write("svc/go.mod", "module example.com/svc\n\ngo 1.21\n\nrequire (\n\texample.com/greet v1.0.0\n\tgolang.org/x/sync v0.10.0\n)\n");
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("golang.org/x/sync v0.10.0"), std::string::npos) << e;
    EXPECT_NE(e.find("svc/go.sum"), std::string::npos) << e;
    EXPECT_TRUE(requests().empty());
}

TEST_F(GoModulesTest, AProxyAnsweringWithAnErrorFailsTheJob) {
    served.erase("/example.com/greet/@v/v1.0.0.mod");
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("example.com/greet v1.0.0"), std::string::npos) << e;
    EXPECT_NE(e.find("status 404"), std::string::npos) << e;
}

TEST_F(GoModulesTest, AMissingGoSumFailsTheJob) {
    Remove(Join(ws, "svc/go.sum"));
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("svc/go.sum doesn't exist"), std::string::npos) << errors(r);
}

TEST_F(GoModulesTest, AVendorDirectoryIsAnError) {
    write("svc/vendor/modules.txt", "");
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("svc/go.mod"), std::string::npos) << e;
    EXPECT_NE(e.find("svc/vendor"), std::string::npos) << e;
}

TEST_F(GoModulesTest, GO003_S05_TheJobFetchesFromTheClientsGoproxyNotTheMachines) {
    // The machine that runs the job has another GOPROXY in its environment;
    // the job's proxy is the one the client set (GO-003 rule 2).
    auto [saved, before] = gopp::os::LookupEnv("GOPROXY");
    gopp::os::Setenv("GOPROXY", "https://other.example");
    auto r = run({"svc"});
    if (before) gopp::os::Setenv("GOPROXY", saved);
    else gopp::os::Unsetenv("GOPROXY");
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requests().size(), 2u);
    // Its fingerprint covers the client's proxy: another one fetches again.
    std::size_t before2 = requests().size();
    goproxy = server->URL.str() + ",direct";
    ASSERT_EQ(run({"svc"}).exit_code, 0) << printed;
    EXPECT_EQ(requests().size(), before2);  // the same proxy URL, so found in the cache
    goproxy = "http://plain.example," + server->URL.str() + "/x";
    EXPECT_EQ(run({"svc"}).exit_code, 1);  // another proxy: not found in the cache, and it has nothing
}

TEST_F(GoModulesTest, GO003_S06_TheFirstHttpsEntryOfAGoproxyListIsTheProxy) {
    goproxy = "http://plain.example," + server->URL.str() + "|direct";
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requests(), (std::vector<std::string>{"/example.com/greet/@v/v1.0.0.zip", "/example.com/greet/@v/v1.0.0.mod"}));
}

TEST_F(GoModulesTest, GO003_S07_AGoproxyWithoutAnHttpsEntryIsAnError) {
    goproxy = "direct";
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("GOPROXY"), std::string::npos) << e;
    EXPECT_NE(e.find("\"direct\""), std::string::npos) << e;
    EXPECT_TRUE(requests().empty());
}

// ---- GO-001 rule 9: the go.stdcache and go.depcache jobs

namespace {

// The files of a job's artifact gocache/ in the local cache, by its
// fingerprint.
std::string cachedGocache(const std::string& cache, const std::string& fp) { return Join(cache, "artifacts", fp.substr(0, 2), fp, "files", "gocache"); }

}  // namespace

// GO-001-S13: an edit of the module's main package runs the go.build job
// alone; the go.stdcache and go.depcache jobs are found in the cache, and
// with the union of their caches go build compiles only the module's own
// package.
TEST_F(GoModulesTest, GO001_S13_TheStandardLibraryAndTheModulesAreCompiledOnceNotByEveryBuild) {
    auto go = goOnPath();
    if (!go) GTEST_SKIP() << "no go on PATH: the Go rules aren't tested (GO-001)";
    write("jolt.workspace", std::string(workspaceText).replace(std::string(workspaceText).find("toolchain = \"gcc\""), 17, "toolchain = [\"gcc\", \"go\"]"));
    write("svc/jolt.build", "task svc {\n  use rule.go.executable\n}\n");
    auto first = run({"svc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_NE(printed.find("succeeded go@linux-amd64-gcc go.stdcache ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded svc@linux-amd64-gcc go.depcache svc ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded svc@linux-amd64-gcc go.build svc ("), std::string::npos) << printed;

    write("svc/main.go", "package main\n\nimport \"example.com/greet\"\n\nfunc main() { println(greet.Hello(), \"edited\") }\n");
    auto second = run({"svc"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_NE(printed.find("succeeded svc@linux-amd64-gcc go.build svc ("), std::string::npos) << printed;
    EXPECT_EQ(printed.find("go.stdcache"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("go.depcache"), std::string::npos) << printed;
    EXPECT_EQ(executed(second), 1u) << printed;

    // The go.build job's GOCACHE: the union of both caches, by their
    // fingerprints.
    std::map<std::string, std::string> fps;
    for (const auto& i : second.instances) {
        for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) fps[i.jobs[k].kind] = i.fingerprints[k];
    }
    ASSERT_TRUE(fps.contains("go.stdcache") && fps.contains("go.depcache")) << printed;
    const std::string tmp = Join(base, "gotmp");
    const std::string gocache = Join(tmp, "gocache");
    for (const char* kind : {"go.stdcache", "go.depcache"}) {
        const std::string dir = cachedGocache(cache, fps[kind]);
        ASSERT_TRUE(IsDir(dir)) << dir;
        for (const auto& rel : WalkTree(dir)) {
            if (IsDir(Join(dir, rel))) continue;
            MkdirAll(Dir(Join(gocache, rel)));
            ASSERT_TRUE(CopyFile(Join(dir, rel), Join(gocache, rel))) << rel;
        }
    }
    // The depcache holds only what it added: none of the standard library's
    // entries.
    for (const auto& rel : WalkTree(cachedGocache(cache, fps["go.depcache"]))) {
        EXPECT_FALSE(Exists(Join(cachedGocache(cache, fps["go.stdcache"]), rel)) && !IsDir(Join(cachedGocache(cache, fps["go.stdcache"]), rel))) << rel;
    }
    MkdirAll(Join(tmp, "home"));
    auto build = gopp::os::exec::Command(*go, "build", "-x", "-trimpath", "-buildvcs=false", "-o", Join(tmp, "svc"), ".");
    build->Dir = Join(ws, "svc");
    build->Env = gopp::os::Environ();
    for (std::string v : {"HOME=" + Join(tmp, "home"), "GOCACHE=" + gocache, "GOPATH=" + Join(tmp, "gopath"), "GOMODCACHE=" + modcache(),
                          std::string("GOFLAGS=-mod=mod"), std::string("GOPROXY=off"), std::string("GOSUMDB=off"), std::string("GOTOOLCHAIN=local"),
                          std::string("GOENV=off"), std::string("GOWORK=off"), std::string("CGO_ENABLED=0")}) {
        build->Env = gopp::append(build->Env, gopp::string(v));
    }
    auto [out, err] = build->CombinedOutput();
    ASSERT_FALSE(err) << gopp::asStringView(out);
    // One compile: the main package's.
    std::istringstream lines{std::string(gopp::asStringView(out))};
    std::string line;
    std::vector<std::string> compiled;
    while (std::getline(lines, line)) {
        if (line.find("/compile -o") != std::string::npos) {
            auto p = line.find(" -p ");
            compiled.push_back(p == std::string::npos ? line : line.substr(p + 4, line.find(' ', p + 4) - p - 4));
        }
    }
    EXPECT_EQ(compiled, std::vector<std::string>{"main"}) << gopp::asStringView(out);
}

// GO-001-S13, for go test (GO-001 rule 9, GO-002 rule 3): the go.stdcache
// and go.depcache jobs hold go test's vet results of the standard library
// and the dependency modules, so that go test with the union of their
// caches vets only the module's own packages.
TEST_F(GoModulesTest, GO001_S13_GoTestCompilesAndVetsOnlyTheModulesOwnPackages) {
    auto go = goOnPath();
    if (!go) GTEST_SKIP() << "no go on PATH: the Go rules aren't tested (GO-001)";
    write("jolt.workspace", std::string(workspaceText).replace(std::string(workspaceText).find("toolchain = \"gcc\""), 17, "toolchain = [\"gcc\", \"go\"]"));
    write("svc/jolt.build", "task svc.test {\n  use rule.go.test\n}\n");
    write("svc/main_test.go", "package main\n\nimport (\n\t\"net/http\"\n\t\"strings\"\n\t\"testing\"\n)\n\n"
                              "func TestMain(t *testing.T) {\n\tif !strings.HasPrefix(http.StatusText(200), \"O\") {\n\t\tt.Fatal(\"no\")\n\t}\n}\n");
    write("svc/lib/lib.go", "package lib\n\nimport (\n\t\"encoding/json\"\n\n\t\"example.com/greet\"\n)\n\n"
                            "func Hello() string { b, _ := json.Marshal(greet.Hello()); return string(b) }\n");
    write("svc/lib/lib_test.go", "package lib\n\nimport \"testing\"\n\nfunc TestHello(t *testing.T) {\n\tif Hello() != `\"hello\"` {\n\t\tt.Fatal(Hello())\n\t}\n}\n");
    auto r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded go@linux-amd64-gcc go.stdcache ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded svc.test@linux-amd64-gcc go.depcache svc ("), std::string::npos) << printed;

    std::map<std::string, std::string> fps;
    for (const auto& i : r.instances) {
        for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) fps[i.jobs[k].kind] = i.fingerprints[k];
    }
    ASSERT_TRUE(fps.contains("go.stdcache") && fps.contains("go.depcache") && fps.contains("go.modules")) << printed;
    const std::string tmp = Join(base, "gotmp");
    const std::string gocache = Join(tmp, "gocache");
    for (const char* kind : {"go.stdcache", "go.depcache"}) {
        const std::string dir = cachedGocache(cache, fps[kind]);
        ASSERT_TRUE(IsDir(dir)) << dir;
        for (const auto& rel : WalkTree(dir)) {
            if (IsDir(Join(dir, rel))) continue;
            MkdirAll(Dir(Join(gocache, rel)));
            ASSERT_TRUE(CopyFile(Join(dir, rel), Join(gocache, rel))) << rel;
        }
    }
    // go test as the go.test job runs it, with -x.
    MkdirAll(Join(tmp, "home"));
    auto test = gopp::os::exec::Command(*go, "test", "-x", "-trimpath", "-count=1", "./...");
    test->Dir = Join(ws, "svc");
    test->Env = gopp::os::Environ();
    for (std::string v : {"HOME=" + Join(tmp, "home"), "GOCACHE=" + gocache, "GOPATH=" + Join(tmp, "gopath"), "GOMODCACHE=" + Join(cache, "artifacts", fps["go.modules"].substr(0, 2), fps["go.modules"], "files", "modcache"),
                          std::string("GOFLAGS=-mod=mod"), std::string("GOPROXY=off"), std::string("GOSUMDB=off"), std::string("GOTOOLCHAIN=local"),
                          std::string("GOENV=off"), std::string("GOWORK=off"), std::string("CGO_ENABLED=0")}) {
        test->Env = gopp::append(test->Env, gopp::string(v));
    }
    auto [out, err] = test->CombinedOutput();
    const std::string output(gopp::asStringView(out));
    ASSERT_FALSE(err) << output;
    // The packages it vets, by the ImportPath of each vet run's vet.cfg,
    // which -x prints: the module's own, none of std or of example.com/greet.
    std::set<std::string> vetted;
    std::istringstream lines(output);
    std::string line;
    std::size_t runs = 0;
    while (std::getline(lines, line)) {
        if (line.find("/vet ") != std::string::npos && line.find("vet.cfg") != std::string::npos) ++runs;
        const auto at = line.find("\"ImportPath\": \"");
        if (at == std::string::npos) continue;
        const auto from = at + 15;
        // A test's variant is "<path> [<path>.test]".
        std::string path = line.substr(from, line.find('"', from) - from);
        vetted.insert(path.substr(0, path.find(' ')));
    }
    EXPECT_FALSE(vetted.empty()) << output;
    for (const auto& p : vetted) EXPECT_TRUE(p == "example.com/svc" || p.starts_with("example.com/svc/")) << p << "\n" << output;
    EXPECT_TRUE(vetted.contains("example.com/svc/lib")) << output;
    EXPECT_LE(runs, 2 * vetted.size()) << output;
}

// GO-001 rule 9: the go.depcache job reads the go.modules job of the task
// instance that declares it, not of another that uses the same caches. svc
// makes the caches' jobs first, then waits between that and declaring its
// jobs (here, for its tool gen); svc.test, of the same module, meanwhile
// declares them and is looked up, which needs the go.depcache job's
// fingerprint, and so that of the go.modules job it reads: svc.test's own,
// which is declared, not svc's, which isn't yet.
TEST_F(GoModulesTest, GO001_TheDepcacheOfATaskThatDeclaresItReadsItsOwnModules) {
    auto go = goOnPath();
    if (!go) GTEST_SKIP() << "no go on PATH: the Go rules aren't tested (GO-001)";
    write("jolt.workspace", std::string(workspaceText).replace(std::string(workspaceText).find("toolchain = \"gcc\""), 17, "toolchain = [\"gcc\", \"go\"]"));
    write("build/rules/stamp.rules", "rule stamp {\n  tool gen = task gen\n  job {\n    outputs = [\"stamp.txt\"]\n    run     = [\"${gen}\", \"${out}/stamp.txt\"]\n  }\n}\n");
    write("gen/jolt.build", "task gen {\n  use rule.go.executable\n}\n");
    write("gen/go.mod", "module example.com/gen\n\ngo 1.21\n");
    write("gen/go.sum", "");
    write("gen/main.go", "package main\n\nimport \"os\"\n\nfunc main() { _ = os.WriteFile(os.Args[1], []byte(\"stamped\\n\"), 0o644) }\n");
    write("svc/jolt.build", "task svc {\n  use rule.go.executable\n  use rule.stamp\n}\n\ntask svc.test {\n  use rule.go.test\n}\n");
    write("svc/main_test.go", "package main\n\nimport \"testing\"\n\nfunc TestOK(t *testing.T) {}\n");
    auto inWindow = std::make_shared<std::atomic<bool>>(false);  // svc made the caches' jobs
    auto lookedUp = std::make_shared<std::atomic<bool>>(false);  // svc.test's go.test job was looked up
    auto waitFor = [](const std::shared_ptr<std::atomic<bool>>& flag) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!flag->load() && std::chrono::steady_clock::now() < until) gopp::time::Sleep(gopp::time::Millisecond * 10);
    };
    printed.clear();
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"svc", "svc.test"};
    o.cache_dir = cache;
    gopp::sync::Mutex printMu;
    o.print = [&](const std::string& s) {
        std::lock_guard lock(printMu);
        printed += s;
    };
    o.http.transport = server->Client().Transport;
    o.goproxy = server->URL.str() + "/";
    o.before_resolve = [=](const std::string& task, const std::string& parent) {
        // svc.test after svc has made the caches' jobs; svc, having made
        // them, until svc.test was looked up.
        if (task == "svc.test" && parent.empty()) waitFor(inWindow);
        if (task == "gen" && parent.starts_with("svc@")) {
            inWindow->store(true);
            waitFor(lookedUp);
        }
    };
    o.before_lookup = [=](const std::string& name) {
        if (name.starts_with("svc.test@") && name.find(" go.test") != std::string::npos) lookedUp->store(true);
    };
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(inWindow->load());
    EXPECT_TRUE(lookedUp->load());
    // One go.depcache job, of svc.test, which read svc.test's go.modules job.
    std::size_t depcaches = 0;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind != "go.depcache") continue;
            ++depcaches;
            EXPECT_EQ(i.name, "svc.test@linux-amd64-gcc");
            for (const auto& in : j.inputs) {
                if (!in.producer.empty() && in.text == "modcache/") {
                    EXPECT_TRUE(in.producer.starts_with("svc.test@")) << in.producer;
                }
            }
        }
    }
    EXPECT_EQ(depcaches, 1u) << printed;
    EXPECT_NE(printed.find("succeeded svc.test@linux-amd64-gcc go.depcache svc ("), std::string::npos) << printed;
}
