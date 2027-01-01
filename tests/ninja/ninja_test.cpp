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

TEST(CMAKE002, ACommandMayNameTheInstallDirectoryButAnEdgeHasNoFileThere) {
    const std::string command = "rule cc\n  command = cc -DETC=/install/etc -c $in -o $out\n";
    auto o = options({"main.c"});
    // Only with an install directory.
    EXPECT_TRUE(std::holds_alternative<std::string>(import(command + "build main.o: cc main.c\n", o)));
    o.install_dir = "/install";
    auto r = import(command + "build main.o: cc main.c\n", o);
    EXPECT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    r = import(command + "build main.o: cc main.c | /install/lib/x.map\n", o);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("/install/lib/x.map"), std::string::npos) << std::get<std::string>(r);
    // A directory whose name only begins like it is another.
    EXPECT_TRUE(std::holds_alternative<std::string>(import("rule cc\n  command = cc -DETC=/installed/etc -c $in -o $out\nbuild main.o: cc main.c\n", o)));
}

TEST(CMAKE002, AnEdgeReadsASourceFileThatTheConfigureStepReadToo) {
    // CMake names each file that it read as the output of a phony edge.
    const std::string text = "rule gen\n  command = gen $in\nrule RERUN_CMAKE\n  command = cmake\n  generator = 1\n"
                             "build x.h: gen /jolt/src/gen.cmake /jolt/src/Inc.cmake /jolt/src/absent\n"
                             "build build.ninja: RERUN_CMAKE /jolt/src/Inc.cmake\nbuild /jolt/src/Inc.cmake: phony\nbuild /jolt/src/absent: phony\n";
    auto o = options({});
    o.source = nullptr;
    o.source_dir = "/jolt/src";
    auto r = import(text, o);
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& v = std::get<std::vector<ninja::Imported>>(r);
    ASSERT_EQ(v.size(), 1u);
    std::vector<std::string> inputs;
    for (const auto& f : v[0].inputs) inputs.push_back(f.path);
    EXPECT_EQ(inputs, (std::vector<std::string>{"gen.cmake", "Inc.cmake"}));
}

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

// A job sees the workspace or artifact that holds the build directory
// mirrored below /jolt/ninja, so that every ../ path names there what it
// names where the build directory is (rules 3, 6 and 10).
TEST(NINJA001, AJobSeesTheBuildDirectoryWhereItIsInItsWorkspaceOrArtifact) {
    EXPECT_EQ(jolt::ninja::JobBuildDir(Value::Path("build")), "/jolt/ninja/build");
    EXPECT_EQ(jolt::ninja::JobBuildDir(Value::Path("a/b")), "/jolt/ninja/a/b");
    EXPECT_EQ(jolt::ninja::JobBuildDir(Value::Path(".")), "/jolt/ninja");
    EXPECT_EQ(jolt::ninja::JobBuildDir(jolt::ninja::BuildDirOf(Value::Generated("gen/job#0", "out/build.ninja"))), "/jolt/ninja/out");
    EXPECT_EQ(jolt::ninja::JobPath("src/a.c"), "/jolt/ninja/src/a.c");
    EXPECT_EQ(jolt::ninja::JobPath("out/"), "/jolt/ninja/out");
}

// A build file generated on macOS names the directory of the job that wrote
// it (rule 6, SANDBOX-001 rule 18).
TEST(NINJA001, AGeneratedFilesPathsOfItsJobsDependenciesAreThoseEveryJobSees) {
    const std::string job = "/Users/me/Library/Caches/jolt/jobs/09339e331aca63e8-41f112d3d0071acd";
    const std::string deps = job + "/deps";
    using jolt::ninja::StagedPaths;
    EXPECT_EQ(StagedPaths("  command = gcc -I" + deps + "/c/dep/tree/include -include " + deps + "/c/dep/vh/v.h -c $in\nbuild a.o: cc a.c | " + deps + "/c/dep/vh/v.h\n"),
              "  command = gcc -I/jolt/deps/c/dep/tree/include -include /jolt/deps/c/dep/vh/v.h -c $in\nbuild a.o: cc a.c | /jolt/deps/c/dep/vh/v.h\n");
    EXPECT_EQ(StagedPaths(deps), "/jolt/deps");
    EXPECT_EQ(StagedPaths("x --sysroot=" + deps + "/s \"" + deps + "/t\""), "x --sysroot=/jolt/deps/s \"/jolt/deps/t\"");
    // Nothing else of the job's, and no other directory of that name.
    for (const std::string& same : {std::string(), std::string("build a: b"), job + "/out/x", deps + "-old/x", std::string("/a/jobs/12/deps/x"),
                                    std::string("/a/jobs/09339e331aca63e8-41f112d3d0071acZ/deps/x")}) {
        EXPECT_EQ(StagedPaths(same), same);
    }
}

// A ../ input that leaves the workspace or artifact that holds the build
// directory fails the import with rule 6's error; one inside it, whatever
// its name, doesn't.
TEST(NINJA001, ADotDotInputOutsideTheBuildDirectorysWorkspaceFailsTheImport) {
    auto o = options({"main.c", "util.c", "../src/x.c", "../../x.c"});
    o.build_dir = "/jolt/ninja/hello";
    o.readable = [](const std::string& rel) { return rel != "../../x.c"; };
    auto r = import(std::string(hello) + "build x.o: cc ../../x.c\ndefault hello x.o\n", o);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string& e = std::get<std::string>(r);
    EXPECT_NE(e.find("\"x.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"../../x.c\""), std::string::npos) << e;
    EXPECT_NE(e.find("neither below the build directory"), std::string::npos) << e;
    auto ok = import(std::string(hello) + "build x.o: cc ../src/x.c\ndefault hello x.o\n", o);
    EXPECT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(ok)) << std::get<std::string>(ok);
}

// An absolute path below a dependency's staged artifact is a file of that
// artifact, by the innermost staged path that holds it (rule 6).
TEST(NINJA001, AFileOfADependencysStagedArtifactIsReadFromIt) {
    auto o = options({"main.c"});
    o.dependencies = {"/jolt/deps/linux-amd64-gcc/dep/headers", "/jolt/deps/linux-amd64-gcc/dep/headers/include/v.h"};
    auto r = import("rule cc\n  command = cc -I/jolt/deps/linux-amd64-gcc/dep/headers/include -c $in -o $out\n"
                    "build main.o: cc main.c | /jolt/deps/linux-amd64-gcc/dep/headers/include/v.h\n",
                    o);
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    using K = ninja::FileRef::Kind;
    EXPECT_EQ(std::get<std::vector<ninja::Imported>>(r).front().inputs,
              (std::vector<ninja::FileRef>{{K::source, "main.c", 0}, {K::dependency, "", 1}, {K::dependency, "include", 0}}));
    // Without it, the path is outside what jobs may read.
    o.dependencies.clear();
    auto none = import("rule cc\n  command = cc -c $in -o $out\nbuild main.o: cc main.c | /jolt/deps/linux-amd64-gcc/dep/headers/include/v.h\n", o);
    ASSERT_TRUE(std::holds_alternative<std::string>(none));
    EXPECT_NE(std::get<std::string>(none).find("/jolt/deps/linux-amd64-gcc/dep/headers/include/v.h"), std::string::npos);
}

TEST(NINJA001, AnEdgeReadsADependencysFileFromItsArtifact) {
    jolt::dsl::DeclaredJob imp;
    imp.id = "gen/ninja#0";
    imp.kind = "ninja.import";
    imp.fields["file"] = Value::Generated("gen/gen#0", "out/build.ninja");
    jolt::ninja::Result r;
    ninja::Imported e;
    e.label = "main.o";
    e.outputs = {"main.o"};
    e.inputs = {{ninja::FileRef::Kind::dependency, "/jolt/deps/linux-amd64-gcc/dep/headers/include/v.h", 0}};
    e.command = {{false, "cc -c main.c -o main.o"}};
    r.edges = {e};
    const std::string encoded = jolt::ninja::Encode(r);
    auto decoded = jolt::ninja::Decode(encoded);
    ASSERT_TRUE(std::holds_alternative<jolt::ninja::Result>(decoded));
    EXPECT_EQ(std::get<jolt::ninja::Result>(decoded).edges.front().inputs, e.inputs);
    auto c = jolt::ninja::CreatedJobs(imp, encoded, false, [](const std::string& p) -> std::optional<Value> {
        if (p != "/jolt/deps/linux-amd64-gcc/dep/headers/include/v.h") return std::nullopt;
        return Value::Generated("dep/hdr#0", "include/v.h");
    });
    ASSERT_TRUE((std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(c))) << std::get<std::string>(c);
    const auto& job = std::get<std::vector<jolt::cmake::native::CreatedJob>>(c).front().job;
    ASSERT_EQ(job.inputs.size(), 1u);
    EXPECT_EQ(job.inputs.front().producer, "dep/hdr#0");
    EXPECT_EQ(job.inputs.front().text, "include/v.h");
    ASSERT_TRUE(job.fields.contains("dependencies"));
    EXPECT_EQ(job.fields.at("dependencies").items.size(), 1u);
    // A path no dependency's artifact holds any more fails.
    auto missing = jolt::ninja::CreatedJobs(imp, encoded, false, [](const std::string&) -> std::optional<Value> { return std::nullopt; });
    ASSERT_TRUE(std::holds_alternative<std::string>(missing));
    EXPECT_NE(std::get<std::string>(missing).find("\"main.o\""), std::string::npos);
}

// deps = msvc (rule 9): the edge's job counts the headers its
// /showIncludes output names, with Ninja's msvc_deps_prefix.
TEST(NINJA001, AnEdgeWithDepsMsvc) {
    auto r = import("rule cl\n  command = clang-cl -showIncludes -c $in -Fo$out\n  deps = msvc\n  msvc_deps_prefix = Remarque : inclusion du fichier :\n"
                    "build main.obj: cl main.c\n",
                    options({"main.c"}));
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& e = std::get<std::vector<ninja::Imported>>(r).front();
    EXPECT_TRUE(e.msvc_deps);
    EXPECT_EQ(e.msvc_deps_prefix, "Remarque : inclusion du fichier :");
    EXPECT_TRUE(e.depfile.empty());
    jolt::ninja::Result res;
    res.edges = {e};
    const std::string encoded = jolt::ninja::Encode(res);
    auto d = jolt::ninja::Decode(encoded);
    ASSERT_TRUE(std::holds_alternative<jolt::ninja::Result>(d));
    EXPECT_TRUE(std::get<jolt::ninja::Result>(d).edges.front().msvc_deps);
    EXPECT_EQ(std::get<jolt::ninja::Result>(d).edges.front().msvc_deps_prefix, "Remarque : inclusion du fichier :");
    jolt::dsl::DeclaredJob imp;
    imp.id = "hello/ninja#0";
    imp.kind = "ninja.import";
    imp.fields["file"] = Value::Path("hello/build.ninja");
    auto c = jolt::ninja::CreatedJobs(imp, encoded, false);
    ASSERT_TRUE((std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(c))) << std::get<std::string>(c);
    const auto& job = std::get<std::vector<jolt::cmake::native::CreatedJob>>(c).front().job;
    EXPECT_EQ(job.fields.at("deps").Plain(), "msvc");
    EXPECT_EQ(job.fields.at("msvc_deps_prefix").Plain(), "Remarque : inclusion du fichier :");
}

// Rule 6: on a deps = msvc edge, a /word that names no existing file or
// directory is an option; a token whose first component exists is a path.
TEST(NINJA001, ASlashWordThatNamesNothingIsAnOption) {
    const std::set<std::string> there = {"/usr", "/usr/include", "/opt", "/opt/x.h"};
    auto exists = [&](const std::string& p) { return there.contains(p); };
    for (const char* option : {"/c", "/nologo", "/showIncludes", "/Fo../build/a.obj", "/Fomain.obj", "/I", "/std:c++20", "/EHsc", "/DFOO=1"}) {
        EXPECT_TRUE(ninja::IsSlashOption(option, exists)) << option;
    }
    for (const char* path : {"/usr/include", "/usr/include/missing.h", "/opt/x.h", "/opt", "-c", "/", "/1", "c"}) {
        EXPECT_FALSE(ninja::IsSlashOption(path, exists)) << path;
    }
}

TEST(NINJA001, WindowsAbsolutePathsHaveADriveLetterOrAServer) {
    for (const char* p : {"C:\\x", "c:/x", "D:\\", "\\\\server\\share", "\\\\server\\share\\x.h"}) EXPECT_TRUE(ninja::IsWindowsAbsolute(p)) << p;
    for (const char* p : {"C:x", "/x", "\\x", "x\\y", "\\\\\\x", "C", ""}) EXPECT_FALSE(ninja::IsWindowsAbsolute(p)) << p;
}

TEST(NINJA001, OnADepsMsvcEdgeSlashOptionsArentAbsolutePaths) {
    auto o = options({"main.c"});
    o.exists = [](const std::string& p) { return p == "/opt" || p == "/opt/vendor"; };
    const std::string rule = "rule cl\n  command = clang-cl /nologo /showIncludes /c $in /Fo$out";
    auto ok = import(rule + "\n  deps = msvc\nbuild main.obj: cl main.c\n", o);
    EXPECT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(ok)) << std::get<std::string>(ok);
    // A path after an option is checked.
    auto inc = import(rule + " /I/opt/vendor/include\n  deps = msvc\nbuild main.obj: cl main.c\n", o);
    ASSERT_TRUE(std::holds_alternative<std::string>(inc));
    EXPECT_NE(std::get<std::string>(inc).find("\"/opt/vendor/include\""), std::string::npos) << std::get<std::string>(inc);
    auto dir = import(rule + " /I/jolt/build/include\n  deps = msvc\nbuild main.obj: cl main.c\n", o);
    EXPECT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(dir)) << std::get<std::string>(dir);
    // A token whose first component exists is a path.
    auto path = import(rule + " /opt/vendor/missing.h\n  deps = msvc\nbuild main.obj: cl main.c\n", o);
    ASSERT_TRUE(std::holds_alternative<std::string>(path));
    EXPECT_NE(std::get<std::string>(path).find("/opt/vendor/missing.h"), std::string::npos);
    // Without deps = msvc, on Linux, /c is an absolute path.
    auto plain = import(rule + "\nbuild main.obj: cl main.c\n", o);
    ASSERT_TRUE(std::holds_alternative<std::string>(plain));
    EXPECT_NE(std::get<std::string>(plain).find("\"/nologo\""), std::string::npos) << std::get<std::string>(plain);
}

TEST(NINJA001, OnAWindowsExecutionPlatformDriveLettersAreAbsolute) {
    auto o = options({"main.c"});
    o.windows = true;
    o.exists = [](const std::string&) { return false; };
    const std::string rule = "rule cl\n  command = cl /nologo /c $in /Fo$out";
    // Every edge's /words are options.
    auto ok = import(rule + "\nbuild main.obj: cl main.c\n", o);
    EXPECT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(ok)) << std::get<std::string>(ok);
    for (const auto& [bad, named] : std::vector<std::pair<std::string, std::string>>{{" C:\\vendor\\v.lib", "C:\\vendor\\v.lib"},
                                                                                     {" /IC:\\vendor\\include", "C:\\vendor\\include"},
                                                                                     {" -IC:/vendor/include", "C:/vendor/include"},
                                                                                     {" \\\\server\\share\\inc", "\\\\server\\share\\inc"}}) {
        auto r = import(rule + bad + "\nbuild main.obj: cl main.c\n", o);
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << bad;
        EXPECT_NE(std::get<std::string>(r).find("\"" + named + "\""), std::string::npos) << bad << ": " << std::get<std::string>(r);
    }
    // One in the workspace is allowed, as an input too.
    o.workspaces = {"C:/ws"};
    auto ws = import(rule + " /IC:\\ws\\include\nbuild main.obj: cl main.c C$:\\ws\\lib\\x.c\n", o);
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(ws)) << std::get<std::string>(ws);
    using K = ninja::FileRef::Kind;
    EXPECT_EQ(std::get<std::vector<ninja::Imported>>(ws).front().inputs,
              (std::vector<ninja::FileRef>{{K::source, "main.c", 0}, {K::workspace, "C:/ws/lib/x.c", 0}}));
}

// Rule 9: a compile's candidates are the files of the tree the build file's
// relative paths reach.
TEST(NINJA001, TheTreeTheBuildFilesRelativePathsReach) {
    auto g = parse("rule cc\n  command = cc -c $in -o $out\nbuild a.o: cc ../src/a.c\nbuild b.o: cc b.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(g, Value::Path("project/build")), "..");
    EXPECT_EQ(jolt::ninja::TreeOf(Value::Path("project/build"), "..").text, "project");
    // No path leaves the build directory: the build directory itself.
    auto inside = parse("rule cc\n  command = cc -Iinc -c $in -o $out\nbuild b.o: cc b.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(inside, Value::Path("project/build")), "");
    EXPECT_EQ(jolt::ninja::TreeOf(Value::Path("project/build"), "").text, "project/build");
    // Paths in commands count: a word, after an option's letters or "=".
    for (const char* cmd : {"cc -I../inc -c $in -o $out", "cc -I ../inc -c $in -o $out", "cl /I../inc /c $in", "cl /imsvc ../inc /c $in",
                            "cc --sysroot=../inc -c $in", "cc \"-I../inc\" -c $in"}) {
        auto c = parse(std::string("rule cc\n  command = ") + cmd + "\nbuild b.o: cc b.c\n");
        EXPECT_EQ(jolt::ninja::ReachedTree(c, Value::Path("project/build")), "..") << cmd;
    }
    // Absolute paths into the workspace, by its directory or where jobs
    // see it, count; others don't.
    const std::vector<std::string> roots = {"/jolt/ninja", "/home/a/ws"};
    auto abs = parse("rule cc\n  command = cc -I/home/a/ws/lib/include -c $in -o $out\nbuild a.o: cc /home/a/ws/lib/a.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(abs, Value::Path("project/build"), roots), "../..");
    EXPECT_EQ(jolt::ninja::ReachedTree(abs, Value::Path("project/build")), "");
    auto job = parse("rule cc\n  command = cc -I/jolt/ninja/project/inc -I/usr/include -I/home/a/other -c $in -o $out\nbuild b.o: cc b.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(job, Value::Path("project/build"), roots), "..");
    auto own = parse("rule cc\n  command = cc -I/home/a/ws/project/build/inc -c $in -o $out\nbuild b.o: cc b.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(own, Value::Path("project/build"), roots), "");
    // The nearest directory that holds them: ../../project/src is in project.
    auto around = parse("rule cc\n  command = cc -c $in -o $out\nbuild a.o: cc ../../project/src/a.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(around, Value::Path("project/build")), "..");
    auto two = parse("rule cc\n  command = cc -c $in -o $out\nbuild a.o: cc ../../lib/a.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(two, Value::Path("x/y")), "../..");
    EXPECT_EQ(jolt::ninja::TreeOf(Value::Path("x/y"), "../..").text, ".");
    // One that leaves the workspace doesn't count.
    auto out = parse("rule cc\n  command = cc -c $in -o $out\nbuild a.o: cc ../../../a.c\n");
    EXPECT_EQ(jolt::ninja::ReachedTree(out, Value::Path("x/y")), "");
    // In a generated build directory: a directory of its artifact.
    Value gen = Value::Generated("gen/gen#0", "out/b/");
    EXPECT_EQ(jolt::ninja::ReachedTree(g, gen), "..");
    EXPECT_EQ(jolt::ninja::TreeOf(gen, "..").text, "out/");
    EXPECT_EQ(jolt::ninja::TreeOf(gen, "..").producer, "gen/gen#0");
    EXPECT_EQ(jolt::ninja::TreeOf(gen, "../..").text, "");
    EXPECT_EQ(jolt::ninja::TreeOf(gen, "").text, "out/b/");
}

TEST(NINJA001, ACompilesJobNamesTheTreeOfItsCandidates) {
    jolt::ninja::Result r;
    r.tree = "..";
    ninja::Imported cc, link;
    cc.label = "a.o";
    cc.outputs = {"a.o"};
    cc.depfile = "a.o.d";
    cc.inputs = {{ninja::FileRef::Kind::source, "../src/a.c", 0}};
    cc.command = {{false, "cc -MD -MF a.o.d -c ../src/a.c -o a.o"}};
    link.label = "app";
    link.outputs = {"app"};
    link.inputs = {{ninja::FileRef::Kind::edge, "a.o", 0}};
    link.command = {{false, "cc a.o -o app"}};
    r.edges = {cc, link};
    const std::string encoded = jolt::ninja::Encode(r);
    auto d = jolt::ninja::Decode(encoded);
    ASSERT_TRUE(std::holds_alternative<jolt::ninja::Result>(d));
    EXPECT_EQ(std::get<jolt::ninja::Result>(d).tree, "..");
    jolt::dsl::DeclaredJob imp;
    imp.id = "project/build/app#0";
    imp.kind = "ninja.import";
    imp.fields["file"] = Value::Path("project/build/build.ninja");
    auto c = jolt::ninja::CreatedJobs(imp, encoded, false);
    ASSERT_TRUE((std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(c))) << std::get<std::string>(c);
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(c);
    ASSERT_EQ(jobs.size(), 2u);
    ASSERT_TRUE(jobs[0].job.fields.contains("tree"));
    EXPECT_EQ(jobs[0].job.fields.at("tree").text, "project");
    EXPECT_FALSE(jobs[1].job.fields.contains("tree"));  // no depfile
    // A damaged tree isn't read.
    std::string bad = encoded;
    bad.replace(bad.find("2 ..\n"), 5, "2 ab\n");
    EXPECT_TRUE(std::holds_alternative<std::string>(jolt::ninja::Decode(bad)));
}
