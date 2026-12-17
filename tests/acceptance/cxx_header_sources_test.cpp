// End-to-end tests of header sources (CXX-012): C and C++ headers in
// cxx.sources, which rule.cxx.library and rule.cxx.executable don't compile
// and give their compiles as candidates, never in an artifact. Their
// rule.cxx.tidy and jolt compdb scenarios are in cxx_tidy_test.cpp and
// compdb_test.cpp.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// CXX-012's Background.
const char* parserBuild = R"(task parser {
  use rule.cxx.library
  cxx.sources = ["src/parse.cpp", "src/lex.cpp", "src/token.hpp"]
  export headers { incpaths = ["src"] }
}
)";

class CxxHeaderSourcesTest : public ::testing::Test {
protected:
    std::string ws, cache, printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "cxxheaders-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("parser/jolt.build", parserBuild);
        write("parser/src/token.hpp", "#pragma once\nconstexpr int token = 1;\n");
        write("parser/src/parse.cpp", "#include \"token.hpp\"\nint parse() { return token; }\n");
        write("parser/src/lex.cpp", "#include \"token.hpp\"\nint lex() { return token + 1; }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult run(std::vector<std::string> requests, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& task) {
        for (const auto& i : r.instances) {
            if (i.task == task) return &i;
        }
        return nullptr;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& task, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        if (const InstanceInfo* i = instance(r, task)) {
            for (const auto& j : i->jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static std::vector<std::string> sources(const std::vector<const jolt::dsl::DeclaredJob*>& js) {
        std::vector<std::string> out;
        for (const auto* j : js) out.push_back(j->fields.at("source").text);
        return out;
    }
    static std::vector<std::string> candidates(const jolt::dsl::DeclaredJob& j) {
        std::vector<std::string> out;
        if (auto it = j.fields.find("candidates"); it != j.fields.end()) {
            for (const auto& v : it->second.items) out.push_back(v.text);
        }
        return out;
    }
};

}  // namespace

// S01, rule 1.
TEST_F(CxxHeaderSourcesTest, CXX012_S01_AHeaderInSourcesIsNoErrorAndIsntCompiled) {
    auto r = run({"parser"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(sources(jobs(r, "parser", "cxx.compile")), (std::vector<std::string>{"parser/src/parse.cpp", "parser/src/lex.cpp"}));
    // No object of it is archived.
    auto archives = jobs(r, "parser", "cxx.archive");
    ASSERT_EQ(archives.size(), 1u);
    for (const auto& in : archives[0]->inputs) EXPECT_EQ(in.text.find("token"), std::string::npos) << in.text;
}

// Rule 1: every header extension, in rule.cxx.executable too.
TEST_F(CxxHeaderSourcesTest, CXX012_EveryHeaderExtensionIsAHeaderSourceOfBothRules) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  cxx.sources = ["main.cpp", "a.h", "a.hh", "a.hpp", "a.hxx", "a.h++", "a.inl", "a.ipp", "a.tpp"]
}
)");
    write("app/main.cpp", "int main() { return 0; }\n");
    for (const char* h : {"a.h", "a.hh", "a.hpp", "a.hxx", "a.h++", "a.inl", "a.ipp", "a.tpp"}) write(std::string("app/") + h, "");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto compiles = jobs(r, "app", "cxx.compile");
    EXPECT_EQ(sources(compiles), (std::vector<std::string>{"app/main.cpp"}));
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_EQ(candidates(*compiles[0]), (std::vector<std::string>{"app/a.h", "app/a.hh", "app/a.hpp", "app/a.hxx", "app/a.h++", "app/a.inl",
                                                                   "app/a.ipp", "app/a.tpp"}));
}

// S02, rule 2.
TEST_F(CxxHeaderSourcesTest, CXX012_S02_AHeaderInSourcesIsReadableByTheTasksCompiles) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"parser"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded parser@linux-amd64-gcc cxx.compile src/parse.cpp.o"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded parser@linux-amd64-gcc cxx.compile src/lex.cpp.o"), std::string::npos) << printed;
    // A candidate of each compile, after its own cxx.candidates.
    for (const auto* c : jobs(r, "parser", "cxx.compile")) EXPECT_EQ(candidates(*c), std::vector<std::string>{"parser/src/token.hpp"});
    // Never in the headers artifact.
    for (const auto& f : WalkTree(Join(ws, ".jolt/out/linux-amd64-gcc/parser"))) EXPECT_EQ(f.find("token"), std::string::npos) << f;
}

// Rule 2: listed in cxx.candidates too, it is one candidate.
TEST_F(CxxHeaderSourcesTest, CXX012_AHeaderSourceAlsoInCxxCandidatesIsOneCandidate) {
    write("parser/src/detail.h", "");
    write("parser/jolt.build", R"(task parser {
  use rule.cxx.library
  cxx.sources    = ["src/parse.cpp", "src/lex.cpp", "src/token.hpp"]
  cxx.candidates = ["src/detail.h", "src/token.hpp"]
}
)");
    auto r = run({"parser"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto* c : jobs(r, "parser", "cxx.compile")) {
        EXPECT_EQ(candidates(*c), (std::vector<std::string>{"parser/src/detail.h", "parser/src/token.hpp"}));
    }
}

// S03, rule 2.
TEST_F(CxxHeaderSourcesTest, CXX012_S03_AHeaderInSourcesIsntExportedToDependentTasks) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [parser]
  cxx.sources = ["main.cpp"]
}
)");
    write("app/main.cpp", "#include \"token.hpp\"\nint main() { return token; }\n");
    auto r = run({"app"}, true);
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r) + printed;
    EXPECT_NE(e.find("failed app@linux-amd64-gcc cxx.compile main.cpp.o"), std::string::npos) << e;
    EXPECT_NE(e.find("token.hpp: No such file or directory"), std::string::npos) << e;
}

// S04, rules 1 and 2: cxx.language overrides, and the compiled header is
// still a candidate of the task's other compiles, which include it, though
// never of its own.
TEST_F(CxxHeaderSourcesTest, CXX012_S04_AHeaderWithCxxLanguageSetIsCompiled) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("parser/jolt.build", std::string(R"(task parser {
  use rule.cxx.library
  cxx.sources = ["src/parse.cpp", "src/lex.cpp", "src/token.hpp"]
  file "src/token.hpp" {
    cxx.language = "c++"
  }
}
)"));
    // An include guard: #pragma once in the file a compile compiles is a
    // warning.
    write("parser/src/token.hpp", "#ifndef TOKEN_HPP\n#define TOKEN_HPP\nconstexpr int token = 1;\n#endif\n");
    auto r = run({"parser"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto compiles = jobs(r, "parser", "cxx.compile");
    EXPECT_EQ(sources(compiles), (std::vector<std::string>{"parser/src/parse.cpp", "parser/src/lex.cpp", "parser/src/token.hpp"}));
    for (const char* o : {"src/parse.cpp.o", "src/lex.cpp.o", "src/token.hpp.o"}) {
        EXPECT_NE(printed.find(std::string("succeeded parser@linux-amd64-gcc cxx.compile ") + o), std::string::npos) << o << "\n" << printed;
    }
    for (const auto* c : compiles) {
        const std::string& src = c->fields.at("source").text;
        const std::vector<std::string> want = src == "parser/src/token.hpp" ? std::vector<std::string>{} : std::vector<std::string>{"parser/src/token.hpp"};
        EXPECT_EQ(candidates(*c), want) << src;
    }
}

// Rule 2: a header with cxx.language set gets a cxx.tidy job, and is a
// candidate of the task's other cxx.tidy jobs, never of its own.
TEST_F(CxxHeaderSourcesTest, CXX012_AHeaderWithCxxLanguageSetIsACandidateOfTheOtherTidyJobs) {
    write("parser/jolt.build", std::string(R"(task parser {
  cxx.sources = ["src/parse.cpp", "src/lex.cpp", "src/token.hpp"]
  use rule.cxx.library
  use rule.cxx.tidy
  file "src/token.hpp" {
    cxx.language = "c++"
  }
}
)"));
    auto r = run({"parser"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto tidies = jobs(r, "parser", "cxx.tidy");
    EXPECT_EQ(sources(tidies), (std::vector<std::string>{"parser/src/parse.cpp", "parser/src/lex.cpp", "parser/src/token.hpp"}));
    for (const auto* t : tidies) {
        const std::string& src = t->fields.at("source").text;
        const std::vector<std::string> want = src == "parser/src/token.hpp" ? std::vector<std::string>{} : std::vector<std::string>{"parser/src/token.hpp"};
        EXPECT_EQ(candidates(*t), want) << src;
    }
}

// Rule 5: a task whose sources are all header sources behaves as one with
// empty cxx.sources.
TEST_F(CxxHeaderSourcesTest, CXX012_ATaskOfOnlyHeaderSourcesIsATaskWithNoSources) {
    write("parser/jolt.build", "task parser {\n  use rule.cxx.library\n  cxx.sources = [\"src/token.hpp\"]\n}\n");
    auto headers = run({"parser"}, false);
    write("parser/jolt.build", "task parser {\n  use rule.cxx.library\n  cxx.sources = []\n}\n");
    auto none = run({"parser"}, false);
    ASSERT_EQ(headers.exit_code, none.exit_code) << errors(headers) << errors(none);
    std::vector<std::string> a, b;
    for (const auto* i : {instance(headers, "parser"), instance(none, "parser")}) {
        ASSERT_NE(i, nullptr);
        auto& out = i == instance(headers, "parser") ? a : b;
        for (const auto& j : i->jobs) out.push_back(j.kind);
    }
    EXPECT_EQ(a, b);
    EXPECT_TRUE(jobs(headers, "parser", "cxx.compile").empty());
}
