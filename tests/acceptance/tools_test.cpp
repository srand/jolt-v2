// End-to-end tests of tools: a task's executable that other rules' jobs run
// (DSL-008).
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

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
    run     = ["${host.sh}", "-c", "g++ -shared -fPIC -o ${out}/libgreet.so \"$1\" && g++ -o ${out}/greet \"$2\" -L${out} -lgreet -Wl,-rpath,'$ORIGIN'", "sh", lib, main]
  }
  export bin {
    program = outputs("greet")
    files   = outputs(".so")
  }
}

rule kit {
  param lib: path
  param hello: path
  param bye: path
  use host.sh
  job {
    inputs  = [lib, hello, bye]
    outputs = ["hello", "bye", "libgreet.so"]
    run     = ["${host.sh}", "-c", "g++ -shared -fPIC -o ${out}/libgreet.so \"$1\" && g++ -o ${out}/hello \"$2\" -L${out} -lgreet -Wl,-rpath,'$ORIGIN' && g++ -o ${out}/bye \"$3\" -L${out} -lgreet -Wl,-rpath,'$ORIGIN'", "sh", lib, hello, bye]
  }
  export bin {
    programs = { hello = outputs("hello"), bye = outputs("bye") }
    files    = outputs(".so")
  }
}

rule farewell {
  param names: list<path>
  tool kit = task kit@exec
  for each n in names {
    job {
      inputs  = [n]
      outputs = ["${n.stem}.txt"]
      run     = ["${kit.bye}", n, "${out}/${n.stem}.txt"]
    }
  }
  export out { files = outputs(".txt") }
}

rule stripping {
  param names: list<path>
  tool kit = task kit@exec
  for each n in names {
    job {
      inputs  = [n]
      outputs = ["${n.stem}.txt"]
      run     = ["${kit.strip}", n]
    }
  }
}

rule greeting {
  param names: list<path>
  tool greet = task greeter@exec
  for each n in names {
    job {
      inputs  = [n]
      outputs = ["${n.stem}.txt"]
      run     = ["${greet}", n, "${out}/${n.stem}.txt"]
    }
  }
  export out { files = outputs(".txt") }
}
)";

class ToolsTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "tools-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        write("greeter/jolt.build", "task greeter {\n  use rule.greeter\n  greeter.lib  = \"src/lib.cpp\"\n  greeter.main = \"src/main.cpp\"\n}\n");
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
        write("kit/jolt.build", "task kit {\n  use rule.kit\n  kit.lib   = \"../greeter/src/lib.cpp\"\n  kit.hello = \"../greeter/src/main.cpp\"\n  kit.bye   = \"src/bye.cpp\"\n}\n");
        write("kit/src/bye.cpp", R"(#include <fstream>
#include <string>
const char* greeting();
int main(int, char** argv) {
    std::ifstream in(argv[1]);
    std::string name;
    in >> name;
    std::ofstream(argv[2]) << "bye, " << name << " (" << greeting() << ")\n";
}
)");
        write("api/jolt.build", "task api {\n  use rule.greeting { names = glob(\"names/*.txt\") }\n}\n");
        write("api/names/a.txt", "alice\n");
        write("api/names/b.txt", "bob\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    std::string read(const std::string& p) {
        return ReadFile(p);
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
    JOLT_SKIP_LINUX_WORKSPACE();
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
    std::string out = Join(ws, ".jolt", "out", "linux-amd64-gcc", "api", "out");
    EXPECT_EQ(read(Join(out, "a.txt")), "hello, alice\n");
    EXPECT_EQ(read(Join(out, "b.txt")), "hello, bob\n");
}

TEST_F(ToolsTest, DSL008_AChangedToolRebuildsTheJobsThatRunIt) {
    ASSERT_EQ(run({"api"}).exit_code, 0);
    write("greeter/src/lib.cpp", "const char* greeting() { return \"hi\"; }\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(read(Join(ws, ".jolt", "out", "linux-amd64-gcc", "api", "out", "a.txt")), "hi, alice\n");
}

TEST_F(ToolsTest, DSL008_S11_ARuleRunsOneOfAToolsNamedPrograms) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("fw/jolt.build", "task fw {\n  use rule.farewell { names = glob(\"../api/names/*.txt\") }\n}\n");
    auto r = run({"fw"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The staged bye ran, and loaded the staged libgreet.so beside it.
    EXPECT_EQ(read(Join(ws, ".jolt", "out", "linux-amd64-gcc", "fw", "out", "a.txt")), "bye, alice (hello)\n");
}

TEST_F(ToolsTest, DSL008_S12_AProgramTheToolDoesntHaveIsAnError) {
    write("fw/jolt.build", "task fw {\n  use rule.stripping { names = glob(\"../api/names/*.txt\") }\n}\n");
    auto r = run({"fw"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("build/rules/test.rules:"), std::string::npos) << e;
    EXPECT_NE(e.find("the tool \"kit\" runs the task \"kit\", whose bin artifact has no program \"strip\"; its programs are \"bye\", \"hello\""),
              std::string::npos) << e;
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.name.starts_with("fw@")) ADD_FAILURE() << "a job of fw exists: " << j.name;
    }
}
