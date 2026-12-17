// Unit tests of rule.ninja's import (NINJA-001): how the edges of a
// handwritten build.ninja's paths are classified, the import's errors, the
// targets' files, and the import job's result and the jobs it creates.
#include "ninja/ninja.hpp"

#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>
#include <vector>

namespace ninja = jolt::cmake::ninja;
using jolt::dsl::Value;

namespace {

ninja::Graph parse(const std::string& text) {
    auto g = ninja::Parse("build.ninja", [&](const std::string& p) -> std::optional<std::string> {
        if (p == "build.ninja") return text;
        return std::nullopt;
    });
    EXPECT_TRUE(std::holds_alternative<ninja::Graph>(g)) << std::get<std::string>(g);
    return std::get<ninja::Graph>(g);
}

// The options of rule.ninja's import of hello/build.ninja, whose source
// files are those of sources, relative to the build directory.
ninja::ImportOptions options(std::set<std::string> sources, std::vector<std::string> targets = {}) {
    ninja::ImportOptions o;
    o.build_dir = "/jolt/build";
    o.file = "hello/build.ninja";
    o.targets = std::move(targets);
    o.source = [sources](const std::string& rel) { return sources.contains(rel); };
    o.workspaces = {"/home/a/ws"};
    o.programs = {{"/nix/store/gcc/bin/cc", "toolchain.cc"}};
    o.allowed = {"/bin/sh"};
    o.allowed_dirs = {"/nix/store/gcc/bin"};
    return o;
}

std::variant<std::vector<ninja::Imported>, std::string> import(const std::string& text, ninja::ImportOptions o) {
    auto g = parse(text);
    o.default_targets = ninja::DefaultTargets(g, o.build_dir);
    return ninja::Import(g, o);
}

const char* hello = "rule cc\n  command = cc -c $in -o $out\nrule link\n  command = cc $in -o $out\n"
                    "build main.o: cc main.c\nbuild util.o: cc util.c\nbuild hello: link main.o util.o\n";

}  // namespace

TEST(NINJA001, SourceFilesEdgeOutputsAndWorkspaceFilesAreClassified) {
    std::string text = std::string(hello) + "build x.o: cc ../common/x.c /home/a/ws/lib/y.c\ndefault hello x.o\n";
    auto r = import(text, options({"main.c", "util.c", "../common/x.c"}));
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& v = std::get<std::vector<ninja::Imported>>(r);
    ASSERT_EQ(v.size(), 4u);
    std::map<std::string, const ninja::Imported*> by;
    for (const auto& e : v) by[e.label] = &e;
    using K = ninja::FileRef::Kind;
    EXPECT_EQ(by.at("main.o")->inputs, (std::vector<ninja::FileRef>{{K::source, "main.c", 0}}));
    EXPECT_EQ(by.at("x.o")->inputs, (std::vector<ninja::FileRef>{{K::source, "../common/x.c", 0}, {K::workspace, "/home/a/ws/lib/y.c", 0}}));
    ASSERT_EQ(by.at("hello")->inputs.size(), 2u);
    EXPECT_EQ(by.at("hello")->inputs[0].kind, K::edge);
    EXPECT_EQ(by.at("hello")->outputs, (std::vector<std::string>{"hello"}));
}

TEST(NINJA001, S07_AnAbsolutePathOutsideWhatJobsMayReadFailsTheImport) {
    auto r = import(std::string(hello) + "build v.o: link /opt/vendor/lib/libv.a\n", options({"main.c", "util.c"}));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string& e = std::get<std::string>(r);
    EXPECT_NE(e.find("\"v.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("/opt/vendor/lib/libv.a"), std::string::npos) << e;
}

TEST(NINJA001, ProgramsOfTheToolchainAndBinShMayBeNamed) {
    auto r = import("rule cc\n  command = /nix/store/gcc/bin/cc -c $in -o $out && /bin/sh -c true && /nix/store/gcc/bin/ld --version\n"
                    "build main.o: cc main.c\n",
                    options({"main.c"}));
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& e = std::get<std::vector<ninja::Imported>>(r).front();
    ASSERT_FALSE(e.command.empty());
    EXPECT_TRUE(e.command.front().placeholder);
    EXPECT_EQ(e.command.front().text, "toolchain.cc");
}

TEST(NINJA001, S08_AnOutputOverASourceFileFailsTheImport) {
    auto r = import(std::string(hello) + "rule copy\n  command = cp $in $out\nbuild util.c: copy main.c\n", options({"main.c", "util.c"}));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string& e = std::get<std::string>(r);
    EXPECT_NE(e.find("\"util.c\""), std::string::npos) << e;
    EXPECT_NE(e.find("source file"), std::string::npos) << e;
}

TEST(NINJA001, AnOutputOutsideTheBuildDirectoryFailsTheImport) {
    auto r = import("rule cc\n  command = cc -c $in -o $out\nbuild ../main.o: cc main.c\n", options({"main.c"}));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("outside the build directory"), std::string::npos) << std::get<std::string>(r);
}

TEST(NINJA001, S09_AMissingInputThatNoEdgeMakesFailsTheImport) {
    auto r = import(std::string(hello) + "build extra.o: cc missing.c\n", options({"main.c", "util.c"}));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string& e = std::get<std::string>(r);
    EXPECT_NE(e.find("\"extra.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"missing.c\""), std::string::npos) << e;
}

TEST(NINJA001, AnUnknownTargetNamesItAndTheFile) {
    auto r = import(hello, options({"main.c", "util.c"}, {"nope"}));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "hello/build.ninja has no target \"nope\"");
}

TEST(NINJA001, DyndepAndGeneratorEdges) {
    auto r = import("rule cc\n  command = cc -c $in -o $out\nbuild main.o: cc main.c\n  dyndep = main.dd\n", options({"main.c", "main.dd"}));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("dyndep"), std::string::npos);
    // A generator edge isn't imported, and isn't a default target.
    auto g = parse(std::string(hello) + "rule gen\n  command = ./configure\n  generator = 1\nbuild build.ninja: gen configure\n");
    EXPECT_EQ(ninja::DefaultTargets(g, "/jolt/build"), (std::vector<std::string>{"hello"}));
}

TEST(NINJA001, TheTargetsFilesFollowPhonyTargetsAndDefaults) {
    auto g = parse(std::string(hello) + "rule gen\n  command = echo > $out\nbuild a.txt: gen\nbuild all: phony hello a.txt main.c\n");
    // Without a default statement, every output no edge reads.
    EXPECT_EQ(ninja::DefaultTargets(g, "/jolt/build"), (std::vector<std::string>{"all"}));
    auto o = options({"main.c", "util.c"});
    EXPECT_EQ(ninja::TargetFiles(g, o), (std::vector<std::string>{"hello", "a.txt"}));
    o.targets = {"main.o", "hello", "main.o"};
    EXPECT_EQ(ninja::TargetFiles(g, o), (std::vector<std::string>{"main.o", "hello"}));
    auto withDefault = parse(std::string(hello) + "default util.o\n");
    EXPECT_EQ(ninja::TargetFiles(withDefault, options({})), (std::vector<std::string>{"util.o"}));
}

TEST(NINJA001, TheResultIsDecodedAsEncoded) {
    jolt::ninja::Result r;
    ninja::Imported e;
    e.label = "main.o";
    e.description = "CC main.o";
    e.depfile = "main.o.d";
    e.outputs = {"main.o"};
    e.inputs = {{ninja::FileRef::Kind::source, "main.c", 0}, {ninja::FileRef::Kind::workspace, "lib/y.c", 0}};
    e.command = {{true, "toolchain.cc"}, {false, " -c main.c"}};
    r.edges = {e};
    r.files = {"main.o"};
    auto d = jolt::ninja::Decode(jolt::ninja::Encode(r));
    ASSERT_TRUE(std::holds_alternative<jolt::ninja::Result>(d)) << std::get<std::string>(d);
    const auto& x = std::get<jolt::ninja::Result>(d);
    EXPECT_FALSE(x.opaque);
    ASSERT_EQ(x.edges.size(), 1u);
    EXPECT_EQ(x.edges[0].inputs, e.inputs);
    EXPECT_EQ(x.edges[0].command, e.command);
    EXPECT_EQ(x.files, r.files);
    EXPECT_TRUE(std::holds_alternative<std::string>(jolt::ninja::Decode("garbage")));
}

TEST(NINJA001, SourcesAreWhereTheBuildDirectoryIs) {
    EXPECT_EQ(jolt::ninja::BuildDirOf(Value::Path("hello/build.ninja")).text, "hello");
    EXPECT_EQ(jolt::ninja::BuildDirOf(Value::Path("build.ninja")).text, ".");
    auto gen = jolt::ninja::BuildDirOf(Value::Generated("gen/job#0", "out/build.ninja"));
    EXPECT_EQ(gen.producer, "gen/job#0");
    EXPECT_EQ(gen.text, "out/");
    EXPECT_EQ(jolt::ninja::SourceAt(Value::Path("hello"), "main.c")->text, "hello/main.c");
    EXPECT_EQ(jolt::ninja::SourceAt(Value::Path("hello"), "../common/x.c")->text, "common/x.c");
    EXPECT_FALSE(jolt::ninja::SourceAt(Value::Path("hello"), "../../x.c"));
    EXPECT_EQ(jolt::ninja::SourceAt(Value::Path("."), "main.c")->text, "main.c");
    EXPECT_EQ(jolt::ninja::SourceAt(gen, "main.c")->text, "out/main.c");
    EXPECT_FALSE(jolt::ninja::SourceAt(gen, "../../x.c"));
}

TEST(NINJA001, TheImportCreatesAnEdgeJobPerEdgeOrOneNinjaJob) {
    jolt::dsl::DeclaredJob imp;
    imp.id = "hello/ninja#0";
    imp.kind = "ninja.import";
    imp.fields["file"] = Value::Path("hello/build.ninja");
    imp.fields["targets"] = Value::List({});
    jolt::ninja::Result r;
    ninja::Imported main;
    main.label = "main.o";
    main.outputs = {"main.o"};
    main.inputs = {{ninja::FileRef::Kind::source, "main.c", 0}};
    main.command = {{false, "cc -c main.c -o main.o"}};
    ninja::Imported link = main;
    link.label = "hello";
    link.outputs = {"hello"};
    link.inputs = {{ninja::FileRef::Kind::edge, "main.o", 0}};
    r.edges = {main, link};
    r.files = {"hello"};
    auto c = jolt::ninja::CreatedJobs(imp, jolt::ninja::Encode(r), false);
    ASSERT_TRUE((std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(c))) << std::get<std::string>(c);
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(c);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(jobs[0].job.kind, "ninja.edge");
    EXPECT_EQ(jobs[0].job.inputs.front().text, "hello/main.c");
    EXPECT_EQ(jobs[0].job.run.front().Plain(), "/bin/sh");
    EXPECT_EQ(jobs[1].job.inputs.front().producer, jobs[0].job.id);
    EXPECT_EQ(jobs[1].job.inputs.front().text, "build/main.o");
    EXPECT_EQ(jobs[1].files, (std::vector<std::pair<std::size_t, std::string>>{{0, "build/hello"}}));
    // On Windows, the command line as it is.
    auto w = jolt::ninja::CreatedJobs(imp, jolt::ninja::Encode(r), true);
    EXPECT_EQ(std::get<std::vector<jolt::cmake::native::CreatedJob>>(w)[0].job.run.size(), 1u);
    // With opaque = true, one ninja job on 4 CPUs.
    r.opaque = true;
    r.edges.clear();
    auto o = jolt::ninja::CreatedJobs(imp, jolt::ninja::Encode(r), false);
    const auto& one = std::get<std::vector<jolt::cmake::native::CreatedJob>>(o);
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(one[0].job.kind, "ninja");
    EXPECT_EQ(one[0].job.resources.cpus, 4);
    EXPECT_EQ(one[0].job.outputs, (std::vector<std::string>{"build/", "build/hello"}));
}
