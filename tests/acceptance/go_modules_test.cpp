// End-to-end tests of the primitive go.modules (GO-003): builds whose job
// fetches the modules of a go.sum from a module proxy implemented in the
// test program (HTTPS with a test certificate, through a transport that
// trusts it), not from the internet. rule.go.executable and rule.go.test
// (GO-001, GO-002) aren't built yet, so a workspace rule declares the job;
// where go is on PATH, go build reads the module cache it writes with the
// network off, as a go.build job will.
#include "engine/session.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;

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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// The go on PATH, if there is one.
std::optional<fs::path> goOnPath() {
    const char* path = std::getenv("PATH");
    std::string p = path ? path : "";
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t c = p.find(':', k);
        std::string dir = p.substr(k, c == std::string::npos ? std::string::npos : c - k);
        std::error_code ec;
        if (!dir.empty() && fs::is_regular_file(fs::path(dir) / "go", ec) && ::access((fs::path(dir) / "go").c_str(), X_OK) == 0) return fs::path(dir) / "go";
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
    fs::path base, ws, cache;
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
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("gomodules-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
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
        std::error_code ec;
        if (!base.empty()) {
            // The module cache is read-only, as go makes it.
            for (auto it = fs::recursive_directory_iterator(base, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ec);
            }
            fs::remove_all(base, ec);
        }
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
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
    fs::path modcache() const { return ws / ".jolt/out/linux-amd64-gcc/svc/modules/modcache"; }
};

}  // namespace

TEST_F(GoModulesTest, GO003_S01_TheModulesOfGoModAreFetchedAndCheckedAgainstGoSum) {
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // One go.modules job fetches the zip and the go.mod from the proxy.
    EXPECT_EQ(requests(), (std::vector<std::string>{"/example.com/greet/@v/v1.0.0.zip", "/example.com/greet/@v/v1.0.0.mod"}));
    EXPECT_NE(printed.find("succeeded svc@linux-amd64-gcc go.modules svc"), std::string::npos) << printed;
    // The module cache in the layout of GOMODCACHE.
    const fs::path dl = modcache() / "cache/download/example.com/greet/@v";
    EXPECT_EQ(readFile(dl / "v1.0.0.mod"), greetMod);
    EXPECT_EQ(readFile(dl / "v1.0.0.ziphash"), zipHash);
    EXPECT_TRUE(fs::exists(dl / "v1.0.0.zip"));
    EXPECT_EQ(readFile(modcache() / "example.com/greet@v1.0.0/greet.go"), greetGo);

    // go build reads it with the network off (GO-001's go.build job).
    auto go = goOnPath();
    if (!go) GTEST_SKIP() << "no go on PATH: go build isn't tried on the module cache (GO-001)";
    const fs::path tmp = base / "gotmp";
    fs::create_directories(tmp / "home");
    std::string cmd = std::format(
        "cd '{}' && HOME='{}' GOCACHE='{}' GOPATH='{}' GOMODCACHE='{}' GOFLAGS=-mod=mod GOPROXY=off GOSUMDB=off GOTOOLCHAIN=local CGO_ENABLED=0 '{}' build -trimpath "
        "-o '{}' . > '{}' 2>&1",
        (ws / "svc").string(), (tmp / "home").string(), (tmp / "gocache").string(), (tmp / "gopath").string(), modcache().string(), go->string(),
        (tmp / "svc").string(), (tmp / "out.txt").string());
    int status = std::system(cmd.c_str());
    ASSERT_EQ(status, 0) << readFile(tmp / "out.txt");
    std::system(std::format("'{}' > '{}' 2>&1", (tmp / "svc").string(), (tmp / "run.txt").string()).c_str());
    EXPECT_EQ(readFile(tmp / "run.txt"), "hello\n");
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
    write("svc/go.sum", readFile(ws / "svc/go.sum") + "\n");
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
    EXPECT_FALSE(fs::exists(modcache()));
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
    fs::remove(ws / "svc/go.sum");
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
    const char* before = std::getenv("GOPROXY");
    std::string saved = before ? before : "";
    ::setenv("GOPROXY", "https://other.example", 1);
    auto r = run({"svc"});
    if (before) ::setenv("GOPROXY", saved.c_str(), 1);
    else ::unsetenv("GOPROXY");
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
