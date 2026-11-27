// End-to-end tests of tools: a task's executable that other rules' jobs run
// (DSL-008).
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

// A rule that builds an executable and the shared library it loads, as
// rule.cxx.executable will (CXX-003), and a rule whose jobs run it.
const char* rules = R"(host sh

rule greeter {
  param lib: path
  param main: path
  use host.sh
  job {
    inputs  = [lib, main]
    outputs = ["greet", "libgreet.so"]
    run     = ["${host.sh}", "-c", "g++ -shared -fPIC -o libgreet.so \"$1\" && g++ -o greet \"$2\" -L. -lgreet -Wl,-rpath,'$ORIGIN'", "sh", lib, main]
  }
  export bin {
    program = outputs("greet")
    files   = outputs(".so")
  }
}

rule greeting {
  param names: list<path>
  tool greet = task greeter [config = exec]
  for each n in names {
    job {
      inputs  = [n]
      outputs = ["${n.stem}.txt"]
      run     = ["${greet}", n, "${out}/${n.stem}.txt"]
    }
  }
}
)";

class ToolsTest : public ::testing::Test {
protected:
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("tools-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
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
        write("build/rules/test.rules", rules);
        write("greeter/jolt.build", "task greeter {\n  use rule.greeter\n  lib  = \"src/lib.cpp\"\n  main = \"src/main.cpp\"\n}\n");
        write("greeter/src/lib.cpp", "const char* greeting() { return \"hello\"; }\n");
        write("greeter/src/main.cpp", R"(#include <fstream>
#include <string>
const char* greeting();
int main(int, char** argv) {
    std::ifstream in(argv[1]);
    std::string name;
    in >> name;
    std::ofstream(argv[2]) << greeting() << ", " << name << "\n";
}
)");
        write("api/jolt.build", "task api {\n  use rule.greeting { names = glob(\"names/*.txt\") }\n}\n");
        write("api/names/a.txt", "alice\n");
        write("api/names/b.txt", "bob\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
};

}  // namespace

TEST_F(ToolsTest, DSL008_S08_AToolRunsWithTheSharedLibrariesBesideIt) {
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;

    // The greeting jobs start after the job that produces the bin artifact
    // of greeter.
    const jolt::engine::JobInfo* build = nullptr;
    std::vector<const jolt::engine::JobInfo*> uses;
    for (const auto& j : r.jobs) {
        if (j.kind != "job") continue;
        if (j.name.starts_with("greeter@")) build = &j;
        if (j.name.starts_with("api@")) uses.push_back(&j);
    }
    ASSERT_NE(build, nullptr);
    ASSERT_EQ(uses.size(), 2u);
    for (const auto* u : uses) EXPECT_GT(u->started, build->finished) << u->name;

    // They ran the staged greet, which loaded the staged libgreet.so.
    fs::path out = ws / ".jolt" / "out" / "linux-amd64-gcc" / "api";
    EXPECT_EQ(read(out / "a.txt"), "hello, alice\n");
    EXPECT_EQ(read(out / "b.txt"), "hello, bob\n");
}

TEST_F(ToolsTest, DSL008_AChangedToolRebuildsTheJobsThatRunIt) {
    ASSERT_EQ(run({"api"}).exit_code, 0);
    write("greeter/src/lib.cpp", "const char* greeting() { return \"hi\"; }\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(read(ws / ".jolt" / "out" / "linux-amd64-gcc" / "api" / "a.txt"), "hi, alice\n");
}
