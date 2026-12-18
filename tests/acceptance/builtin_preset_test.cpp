// End-to-end tests of the builtin presets (DSL-032): preset.release,
// preset.debug and the others apply like a workspace's presets without
// being defined in the workspace, and their names are reserved. The
// compiles' commands are those cxx::Translate makes of the fields their
// rules evaluated, and the Rust task's profile the field of its rust.build
// job; S04 runs its archive job.
#include "cxx/primitives.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of DSL-032.feature: the configurations debug and release,
// a C++ executable app and a Rust executable tool.
const char* build = R"(task app {
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
}

task tool {
  use rule.rust.executable
}
)";

const char* workspace = R"(workspace {
  default_config = debug
  rules          = "rules"
}

config debug {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "rust"]
}

config release {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "rust"]
}
)";

class BuiltinPresetTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "builtin-preset-" + std::to_string(gopp::os::Getpid()) + "-" +
                                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspace);
        write("jolt.build", build);
        write("rules/.keep", "");
        write("main.cpp", "int main() { return 0; }\n");
        write("Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
        write("Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
        write("src/main.rs", "fn main() {}\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The file as it is, with text in place of from.
    void replace(const std::string& file, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, file));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(file, s);
    }
    SessionResult session(std::vector<std::string> requests, bool jobs) {
        SessionOptions o;
        o.print = [](const std::string&) {};
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        o.stage_after = std::chrono::hours(1);
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    // The command of the instance's compile of source, as one string: text
    // as is, ${placeholder} and <path>.
    static std::string compile(const SessionResult& r, const std::string& name, const std::string& source) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return "(no instance " + name + ")";
        for (const auto& j : i->jobs) {
            if (j.kind != "cxx.compile") continue;
            auto src = j.fields.find("source");
            if (src == j.fields.end() || !src->second.text.ends_with(source)) continue;
            jolt::cxx::Context ctx;
            ctx.toolchain = "gcc";
            ctx.target_os = "linux";
            ctx.target_arch = "amd64";
            auto c = jolt::cxx::Translate(j.kind, j.fields, ctx);
            if (auto* e = std::get_if<std::string>(&c)) return "(error " + *e + ")";
            std::string s;
            for (const auto& a : std::get<jolt::cxx::Command>(c).run) {
                s += " ";
                for (const auto& seg : a.segments) {
                    if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
                    if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
                    if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + seg.text + ">";
                }
            }
            return s + " ";
        }
        return "(no compile of " + source + " in " + name + ")";
    }
    // The cargo profile of the instance's rust.build job.
    static std::string profile(const SessionResult& r, const std::string& name) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return "(no instance " + name + ")";
        for (const auto& j : i->jobs) {
            if (j.kind != "rust.build") continue;
            auto p = j.fields.find("profile");
            return p == j.fields.end() ? std::string("(no profile)") : p->second.Plain();
        }
        return "(no rust.build in " + name + ")";
    }
    static bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }
};

}  // namespace

TEST_F(BuiltinPresetTest, DSL032_S01_AConfigurationAppliesPresetReleaseToEveryTask) {
    replace("jolt.workspace", "config release {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n",
            "config release {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n  use preset.release\n");
    auto r = evaluate({"app@release", "tool@release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@release", "main.cpp");
    EXPECT_TRUE(has(c, "-O2")) << c;
    EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
    EXPECT_FALSE(has(c, "-g")) << c;
    EXPECT_EQ(profile(r, "tool@release"), "release");
}

TEST_F(BuiltinPresetTest, DSL032_S02_PresetDebugCompilesWithDebugInformation) {
    replace("jolt.workspace", "config debug {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n",
            "config debug {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n  use preset.debug\n");
    auto r = evaluate({"app@debug", "tool@debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@debug", "main.cpp");
    EXPECT_TRUE(has(c, "-Og")) << c;
    EXPECT_TRUE(has(c, "-g")) << c;
    EXPECT_FALSE(has(c, "-DNDEBUG")) << c;
    EXPECT_EQ(profile(r, "tool@debug"), "dev");
}

TEST_F(BuiltinPresetTest, DSL032_S03_ATaskOverridesAPresetsValue) {
    replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n",
            "  use preset.release_debug_info\n  cxx.sources  = [\"main.cpp\"]\n  cxx.optimize = \"size\"\n");
    auto r = evaluate({"app@release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@release", "main.cpp");
    EXPECT_TRUE(has(c, "-Os")) << c;
    EXPECT_FALSE(has(c, "-O2")) << c;
    EXPECT_TRUE(has(c, "-g")) << c;
    EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
}

TEST_F(BuiltinPresetTest, DSL032_S04_ValuesOfAFamilyTheTaskDoesntUseAreIgnored) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("jolt.build", std::string(build) + "\ntask notes {\n  use preset.release\n  use rule.archive { dir = \"docs\" }\n}\n");
    write("docs/readme.txt", "notes\n");
    auto r = session({"notes@release"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // In a configuration too, for every language's values.
    replace("jolt.workspace", "config release {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n",
            "config release {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n  use preset.min_size\n");
    auto c = session({"notes@release"}, true);
    ASSERT_EQ(c.exit_code, 0) << errors(c);
}

TEST_F(BuiltinPresetTest, DSL032_S05_AWorkspacePresetMayNotTakeABuiltinName) {
    write("jolt.build", std::string("# Our presets.\n\npreset release { cxx.optimize = \"speed\" }\n\n") + build);
    auto r = evaluate({"app"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("preset.release"), std::string::npos) << e;
    EXPECT_NE(e.find("builtin preset"), std::string::npos) << e;
}

TEST_F(BuiltinPresetTest, DSL032_S06_AWorkspacePresetMayNotUseABuiltinFamilysPrefix) {
    write("jolt.build", std::string("# Our presets.\n\n# The C++ standard.\n\npreset cxx.mine { cxx.std = \"c++26\" }\n\n") + build);
    auto r = evaluate({"app"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("jolt.build:5:"), std::string::npos) << e;
    EXPECT_NE(e.find("preset.cxx.mine"), std::string::npos) << e;
    EXPECT_NE(e.find("family cxx"), std::string::npos) << e;
}

// npm is a builtin family (DSL-008 rule 3) before Jolt ships its rules.
TEST_F(BuiltinPresetTest, DSL032_AWorkspacePresetMayNotUseTheNpmFamilysPrefix) {
    write("jolt.build", std::string("preset npm.mine { cxx.std = \"c++26\" }\n\n") + build);
    auto r = evaluate({"app"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("preset.npm.mine"), std::string::npos) << e;
    EXPECT_NE(e.find("family npm"), std::string::npos) << e;
}

// Rule 2: a name of one part that isn't a builtin preset is the
// workspace's, even if it is a family's name; and an included
// workspace's presets are checked too.
TEST_F(BuiltinPresetTest, DSL032_AFamilysNameAloneIsntReserved) {
    write("jolt.build", std::string("preset cxx {\n  cxx.std = \"c++26\"\n}\n\n") + build);
    replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n", "  use preset.cxx\n  cxx.sources = [\"main.cpp\"]\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(has(compile(r, "app@debug", "main.cpp"), "-std=c++26"));
}

TEST_F(BuiltinPresetTest, DSL032_AnIncludedWorkspacesPresetMayNotTakeABuiltinName) {
    replace("jolt.workspace", "  rules          = \"rules\"\n", "  rules          = \"rules\"\n  include        = [\"third_party/zlib\"]\n");
    write("third_party/zlib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("third_party/zlib/rules/.keep", "");
    write("third_party/zlib/jolt.build", "preset debug {\n  cxx.optimize = \"none\"\n}\n");
    auto r = evaluate({"app"});
    ASSERT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("preset.debug"), std::string::npos) << errors(r);
}

// Rule 1: in a use block, in a preset and as a final preset, as a
// workspace preset would be.
TEST_F(BuiltinPresetTest, DSL032_ABuiltinPresetAppliesWhereAWorkspacePresetDoes) {
    write("jolt.build", R"(preset mine {
  use preset.cxx.min_size
}

task app {
  use rule.cxx.executable { use preset.cxx.release }
  cxx.sources = ["main.cpp"]
}

task lib {
  use preset.mine
  use rule.cxx.library
  cxx.sources = ["main.cpp"]
}

task strict {
  use final preset.cxx.debug
  use rule.cxx.library
  cxx.sources = ["main.cpp"]
}
)");
    auto r = evaluate({"app", "lib", "strict"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(has(compile(r, "app@debug", "main.cpp"), "-O2"));
    EXPECT_TRUE(has(compile(r, "lib@debug", "main.cpp"), "-Os"));
    EXPECT_TRUE(has(compile(r, "lib@debug", "main.cpp"), "-DNDEBUG"));
    EXPECT_TRUE(has(compile(r, "strict@debug", "main.cpp"), "-Og"));
    // A task's = after a final builtin preset's is the error of DSL-020
    // rule 13.
    replace("jolt.build", "  use final preset.cxx.debug\n", "  use final preset.cxx.debug\n  cxx.optimize = \"speed\"\n");
    auto f = evaluate({"strict"});
    ASSERT_NE(f.exit_code, 0);
    EXPECT_NE(errors(f).find("cxx.optimize"), std::string::npos) << errors(f);
}

// The values of each builtin preset of DSL-032 rules 3 to 5 and 7,
// CXX-011 rule 6, CXX-013 rule 10 and GO-001 rule 8, as jolt inspect
// shows them (ENGINE-009).
TEST_F(BuiltinPresetTest, DSL032_TheBuiltinPresetsValues) {
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    SessionOptions o;
    o.print = [](const std::string&) {};
    o.cwd = ws;
    o.cache_dir = cache;
    auto values = [&](const std::string& name) {
        std::string s;
        for (const auto& d : InspectDefinitions(o, "preset." + name).definitions) {
            EXPECT_TRUE(d.builtin) << name;
            for (const auto& u : d.uses) s += "use preset." + u + "\n";
            for (const auto& v : d.values) s += v.name + " " + v.op + " " + v.text + "\n";
        }
        return s;
    };
    EXPECT_EQ(values("cxx.release"), "cxx.optimize = \"speed\"\ncxx.debug_info = false\ncxx.defines += [\"NDEBUG\"]\n");
    EXPECT_EQ(values("cxx.release_debug_info"),
              "cxx.optimize = \"speed\"\ncxx.debug_info = true\ncxx.debug_level = \"full\"\ncxx.defines += [\"NDEBUG\"]\n");
    EXPECT_EQ(values("cxx.debug"), "cxx.optimize = \"debug\"\ncxx.debug_info = true\ncxx.debug_level = \"full\"\n");
    EXPECT_EQ(values("cxx.min_size"), "cxx.optimize = \"size\"\ncxx.debug_info = false\ncxx.defines += [\"NDEBUG\"]\n");
    EXPECT_EQ(values("cxx.strict"), "cxx.warnings = \"strict\"\n");
    EXPECT_EQ(values("cxx.asan"), "cxx.sanitizers = [\"address\", \"undefined\"]\n");
    EXPECT_EQ(values("cxx.ubsan"), "cxx.sanitizers = [\"undefined\"]\n");
    EXPECT_EQ(values("cxx.tsan"), "cxx.sanitizers = [\"thread\"]\n");
    // Rule 7: those of CXX-011, CXX-013 and GO-001.
    EXPECT_EQ(values("cxx.msan"), "cxx.sanitizers = [\"memory\"]\n");
    EXPECT_EQ(values("cxx.lto"), "cxx.lto = true\n");
    EXPECT_EQ(values("cxx.hardened"), "cxx.hardening = true\n");
    EXPECT_EQ(values("cxx.profiling"), "cxx.frame_pointers = true\ncxx.debug_info = true\n");
    // And CXX-015's; preset.release_debug_info doesn't use it (CXX-015 rule 15).
    EXPECT_EQ(values("cxx.split_debug"), "cxx.split_debug = true\n");
    EXPECT_EQ(values("go.race"), "go.race = true\n");
    // And LINT-001's.
    EXPECT_EQ(values("lint.clang_format"), "lint.program = host.clang-format\nlint.mode = \"format\"\nlint.args = []\n"
                                           "lint.config_names = [\".clang-format\", \"_clang-format\"]\nlint.batch = 1\n");
    EXPECT_EQ(values("lint.shellcheck"), "lint.program = host.shellcheck\nlint.mode = \"check\"\nlint.args = [\"--format=gcc\"]\n"
                                         "lint.config_names = [\".shellcheckrc\", \"shellcheckrc\"]\nlint.batch = 1\n");
    EXPECT_EQ(values("lint.ruff_check"), "lint.program = host.ruff\nlint.mode = \"check\"\nlint.args = [\"check\", \"--no-cache\", \"--output-format=concise\"]\n"
                                         "lint.config_names = [\"pyproject.toml\", \"ruff.toml\", \".ruff.toml\"]\nlint.batch = 1\n");
    EXPECT_EQ(values("lint.ruff_format"), "lint.program = host.ruff\nlint.mode = \"format\"\nlint.stdin = true\n"
                                          "lint.args = [\"format\", \"--no-cache\", \"--stdin-filename\", \"\\${file}\"]\n"
                                          "lint.config_names = [\"pyproject.toml\", \"ruff.toml\", \".ruff.toml\"]\nlint.batch = 1\n");
    EXPECT_EQ(values("lint.gofmt"), "lint.program = host.gofmt\nlint.mode = \"format\"\nlint.args = []\nlint.config_names = []\nlint.batch = 1\n");
    EXPECT_EQ(values("lint.rustfmt"), "lint.program = host.rustfmt\nlint.mode = \"format\"\nlint.stdin = true\nlint.args = [\"--emit\", \"stdout\"]\n"
                                      "lint.config_names = [\"rustfmt.toml\", \".rustfmt.toml\"]\nlint.batch = 1\n");
    EXPECT_EQ(values("rust.release"), "rust.profile = \"release\"\n");
    EXPECT_EQ(values("rust.debug"), "rust.profile = \"dev\"\n");
    EXPECT_EQ(values("go.release"), "go.ldflags += [\"-s\", \"-w\"]\n");
    EXPECT_EQ(values("zig.release"), "zig.optimize = \"ReleaseSafe\"\n");
    EXPECT_EQ(values("zig.debug"), "zig.optimize = \"Debug\"\n");
    EXPECT_EQ(values("zig.min_size"), "zig.optimize = \"ReleaseSmall\"\n");
    EXPECT_EQ(values("release"), "use preset.cxx.release\nuse preset.rust.release\nuse preset.go.release\nuse preset.zig.release\n");
    EXPECT_EQ(values("release_debug_info"),
              "use preset.cxx.release_debug_info\nuse preset.rust.release\nuse preset.go.release\nuse preset.zig.release\n");
    EXPECT_EQ(values("debug"), "use preset.cxx.debug\nuse preset.rust.debug\nuse preset.zig.debug\n");
    EXPECT_EQ(values("min_size"), "use preset.cxx.min_size\nuse preset.rust.release\nuse preset.go.release\nuse preset.zig.min_size\n");
}
