// Unit tests of rule.cmake's native mode (CMAKE-002): reading a Ninja graph, the
// edges an import takes from it, and the commands of its primitives.
#include "cmake/native.hpp"
#include "cmake/ninja.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <string>

using namespace jolt;
using namespace jolt::cmake;
using dsl::Value;

namespace {

ninja::Graph parse(const std::map<std::string, std::string>& files, const std::string& top = "build.ninja") {
    auto g = ninja::Parse(top, [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        if (it == files.end()) return std::nullopt;
        return it->second;
    });
    if (auto* e = std::get_if<std::string>(&g)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<ninja::Graph>(g);
}

std::string parseError(const std::string& text) {
    auto g = ninja::Parse("build.ninja", [&](const std::string&) -> std::optional<std::string> { return text; });
    auto* e = std::get_if<std::string>(&g);
    return e ? *e : std::string("(parsed)");
}

const ninja::Edge* edge(const ninja::Graph& g, const std::string& out) {
    for (const auto& e : g.edges) {
        if (!e.outputs.empty() && e.outputs.front() == out) return &e;
    }
    return nullptr;
}

ninja::ImportOptions options(std::vector<std::string> configured = {"build.ninja", "CMakeCache.txt"}) {
    ninja::ImportOptions o;
    o.source_dir = native::SourceDir;
    o.build_dir = native::BuildDir;
    o.programs = {{"/usr/bin/gcc", "toolchain.cc"}, {"/usr/bin/ar", "toolchain.ar"}, {"/opt/cmake/bin/cmake", "host.cmake"}};
    o.allowed = {"/bin/sh"};
    o.configured = [configured](const std::string& p) { return std::find(configured.begin(), configured.end(), p) != configured.end(); };
    return o;
}

std::variant<std::vector<ninja::Imported>, std::string> import(const std::string& text, const ninja::ImportOptions& o = options()) {
    return ninja::Import(parse({{"build.ninja", text}}), o);
}

std::vector<ninja::Imported> imported(const std::string& text, const ninja::ImportOptions& o = options()) {
    auto r = import(text, o);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<std::vector<ninja::Imported>>(r);
}

std::string importError(const std::string& text, const ninja::ImportOptions& o = options()) {
    auto r = import(text, o);
    auto* e = std::get_if<std::string>(&r);
    return e ? *e : std::string("(imported)");
}

std::string command(const ninja::Imported& e) {
    std::string s;
    for (const auto& p : e.command) s += p.placeholder ? "${" + p.text + "}" : p.text;
    return s;
}

// A small graph as CMake writes it: two compiles, an archive, a tool outside
// all, and the edges of CMake's own targets.
const char* miniNinja = R"(ninja_required_version = 1.5
include CMakeFiles/rules.ninja
cmake_ninja_workdir = /jolt/build/
build cmake_object_order_depends_target_mini: phony || gen.h
build CMakeFiles/mini.dir/a.c.o: C_COMPILER /jolt/src/a.c || cmake_object_order_depends_target_mini
  DEP_FILE = CMakeFiles/mini.dir/a.c.o.d
  INCLUDES = -I/jolt/build
build CMakeFiles/mini.dir/b.c.o: C_COMPILER /jolt/src/b.c || cmake_object_order_depends_target_mini
  DEP_FILE = CMakeFiles/mini.dir/b.c.o.d
build libmini.a: C_STATIC_LIBRARY_LINKER CMakeFiles/mini.dir/a.c.o CMakeFiles/mini.dir/b.c.o
  TARGET_FILE = libmini.a
  PRE_LINK = :
  POST_BUILD = :
build minitool: C_EXECUTABLE_LINKER /jolt/src/tool.c | libmini.a
  TARGET_FILE = minitool
build gen.h | ${cmake_ninja_workdir}gen.h: CUSTOM_COMMAND /jolt/src/gen.py
  COMMAND = cd /jolt/build && python3 /jolt/src/gen.py /jolt/build/gen.h
  DESC = Generating gen.h
build CMakeFiles/install.util: CUSTOM_COMMAND all
  COMMAND = cd /jolt/build && /opt/cmake/bin/cmake -P cmake_install.cmake
  DESC = Install the project...
build install: phony CMakeFiles/install.util
build mini: phony libmini.a
build all: phony libmini.a
build build.ninja: RERUN_CMAKE | /opt/cmake/share/Modules/CMakeCInformation.cmake /jolt/src/CMakeLists.txt
default all
)";

const char* miniRules = R"(rule C_COMPILER
  depfile = $DEP_FILE
  deps = gcc
  command = ${LAUNCHER}/usr/bin/gcc $DEFINES $INCLUDES -MD -MT $out -MF $DEP_FILE -o $out -c $in
  description = Building C object $out
rule C_STATIC_LIBRARY_LINKER
  command = $PRE_LINK && /opt/cmake/bin/cmake -E rm -f $TARGET_FILE && /usr/bin/ar qcD $TARGET_FILE $in && $POST_BUILD
  description = Linking C static library $TARGET_FILE
rule C_EXECUTABLE_LINKER
  command = /usr/bin/gcc $in -o $TARGET_FILE
  description = Linking C executable $TARGET_FILE
rule CUSTOM_COMMAND
  command = $COMMAND
  description = $DESC
rule RERUN_CMAKE
  command = /opt/cmake/bin/cmake --regenerate-during-build -S/jolt/src -B/jolt/build
  description = Re-running CMake...
  generator = 1
)";

std::vector<ninja::Imported> importMini(std::vector<std::string> targets = {}) {
    auto o = options({"build.ninja", "CMakeCache.txt", "CMakeFiles/rules.ninja", "cmake_install.cmake"});
    o.targets = std::move(targets);
    auto r = ninja::Import(parse({{"build.ninja", miniNinja}, {"CMakeFiles/rules.ninja", miniRules}}), o);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<std::vector<ninja::Imported>>(r);
}

const ninja::Imported* find(const std::vector<ninja::Imported>& v, const std::string& label) {
    for (const auto& e : v) {
        if (e.label == label) return &e;
    }
    return nullptr;
}

std::string text(const Value& a) {
    std::string s;
    for (const auto& seg : a.segments) s += seg.kind == dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
    return s;
}

}  // namespace

// ---- reading build.ninja

TEST(CMAKE002, NinjaRulesAreExpandedWithTheEdgesVariables) {
    auto g = parse({{"build.ninja", miniNinja}, {"CMakeFiles/rules.ninja", miniRules}});
    const auto* a = edge(g, "CMakeFiles/mini.dir/a.c.o");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->command, "/usr/bin/gcc  -I/jolt/build -MD -MT CMakeFiles/mini.dir/a.c.o -MF CMakeFiles/mini.dir/a.c.o.d -o CMakeFiles/mini.dir/a.c.o -c /jolt/src/a.c");
    EXPECT_EQ(a->description, "Building C object CMakeFiles/mini.dir/a.c.o");
    EXPECT_EQ(a->depfile, "CMakeFiles/mini.dir/a.c.o.d");
    EXPECT_EQ(a->deps, "gcc");
    EXPECT_EQ(a->explicit_inputs, 1u);
    EXPECT_EQ(a->inputs, (std::vector<std::string>{"/jolt/src/a.c", "cmake_object_order_depends_target_mini"}));
    // A path with a file variable, made canonical.
    const auto* gen = edge(g, "gen.h");
    ASSERT_TRUE(gen);
    EXPECT_EQ(gen->outputs, (std::vector<std::string>{"gen.h", "/jolt/build/gen.h"}));
    EXPECT_EQ(gen->explicit_outputs, 1u);
    EXPECT_TRUE(edge(g, "build.ninja")->generator);
    EXPECT_EQ(g.defaults, (std::vector<std::string>{"all"}));
}

TEST(CMAKE002, NinjaEscapesContinuationsAndScopes) {
    auto g = parse({{"build.ninja", "v = outer\n"
                                    "rule r\n"
                                    "  command = echo $v $in > $out\n"
                                    "# a comment\n"
                                    "build a$ b: r x$:y $\n"
                                    "    z | imp || order\n"
                                    "  v = edge\n"
                                    "subninja sub.ninja\n"
                                    "build c: r a$$b\n"},
                    {"sub.ninja", "v = inner\nrule s\n  command = $v\nbuild d: s\n"}});
    ASSERT_EQ(g.edges.size(), 3u);
    const auto* a = edge(g, "a b");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->inputs, (std::vector<std::string>{"x:y", "z", "imp", "order"}));
    EXPECT_EQ(a->explicit_inputs, 2u);
    EXPECT_EQ(a->command, "echo edge 'x:y' z > 'a b'");
    // A subninja's variables and rules stay in its scope.
    EXPECT_EQ(edge(g, "d")->command, "inner");
    EXPECT_EQ(edge(g, "c")->command, "echo outer 'a$b' > c");
}

TEST(CMAKE002, AnUnparsableBuildNinjaNamesTheFileTheLineAndWhatWasExpected) {
    EXPECT_EQ(parseError("rule r\n  command = x\nbuild a r\n"), "build.ninja:3: expected \":\" after the outputs of build");
    EXPECT_EQ(parseError("build a: nosuchrule\n"), "build.ninja:1: there is no rule named \"nosuchrule\"");
    EXPECT_EQ(parseError("x\n"), "build.ninja:1: expected \"=\" after the variable name \"x\"");
    EXPECT_EQ(parseError("rule r\n  command = $\"\n"), "build.ninja:2: expected a variable, \"$$\", \"$ \", \"$:\" or a line break after \"$\"");
    auto g = ninja::Parse("build.ninja", [](const std::string& p) -> std::optional<std::string> {
        if (p == "build.ninja") return std::string("include CMakeFiles/rules.ninja\n");
        if (p == "CMakeFiles/rules.ninja") return std::string("rule r\n\n  command\n");
        return std::nullopt;
    });
    ASSERT_TRUE(std::holds_alternative<std::string>(g));
    EXPECT_EQ(std::get<std::string>(g), "CMakeFiles/rules.ninja:3: expected \"=\" after the variable name \"command\"");
}

// ---- importing the edges a build needs

TEST(CMAKE002, S01_OneJobPerEdgeThatAllAndTheInstallStepNeed) {
    auto v = importMini();
    std::vector<std::string> labels;
    for (const auto& e : v) labels.push_back(e.label);
    EXPECT_EQ(labels, (std::vector<std::string>{"gen.h", "CMakeFiles/mini.dir/a.c.o", "CMakeFiles/mini.dir/b.c.o", "libmini.a"}));
    const auto* a = find(v, "CMakeFiles/mini.dir/a.c.o");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->description, "Building C object CMakeFiles/mini.dir/a.c.o");
    EXPECT_EQ(a->depfile, "CMakeFiles/mini.dir/a.c.o.d");
    EXPECT_EQ(a->outputs, (std::vector<std::string>{"CMakeFiles/mini.dir/a.c.o"}));
    // The phony order-only input stands for gen.h, which an imported edge builds.
    EXPECT_EQ(a->inputs, (std::vector<ninja::FileRef>{{ninja::FileRef::Kind::source, "a.c", 0}, {ninja::FileRef::Kind::edge, "gen.h", 0}}));
    EXPECT_EQ(command(*a), "${toolchain.cc}  -I/jolt/build -MD -MT CMakeFiles/mini.dir/a.c.o -MF CMakeFiles/mini.dir/a.c.o.d -o CMakeFiles/mini.dir/a.c.o -c /jolt/src/a.c");
    const auto* lib = find(v, "libmini.a");
    ASSERT_TRUE(lib);
    EXPECT_EQ(lib->depfile, "");
    EXPECT_EQ(lib->inputs, (std::vector<ninja::FileRef>{{ninja::FileRef::Kind::edge, "CMakeFiles/mini.dir/a.c.o", 1},
                                                        {ninja::FileRef::Kind::edge, "CMakeFiles/mini.dir/b.c.o", 2}}));
    EXPECT_EQ(command(*lib), ": && ${host.cmake} -E rm -f libmini.a && ${toolchain.ar} qcD libmini.a CMakeFiles/mini.dir/a.c.o CMakeFiles/mini.dir/b.c.o && :");
    // An implicit output that names the same file as the explicit one.
    EXPECT_EQ(find(v, "gen.h")->outputs, (std::vector<std::string>{"gen.h"}));
}

TEST(CMAKE002, S12_OnlyTheEdgesTheTargetsNeedAreImported) {
    for (const auto& e : importMini()) EXPECT_NE(e.label, "minitool");
    auto v = importMini({"minitool"});
    EXPECT_TRUE(find(v, "minitool"));
    EXPECT_FALSE(find(v, "nosuch"));
    auto o = options();
    o.targets = {"nosuch"};
    EXPECT_EQ(importError("build all: phony\n", o), "build.ninja has no target \"nosuch\"");
}

TEST(CMAKE002, S08_AnEdgeWithDyndepFailsTheImport) {
    EXPECT_EQ(importError("rule cxx\n  command = /usr/bin/gcc -c $in -o $out\n"
                          "build m.o: cxx /jolt/src/m.cppm || m.dd\n  dyndep = m.dd\n"
                          "build m.dd: cxx /jolt/src/m.cppm\n"
                          "build all: phony m.o\n"),
              "the edge \"m.o\" has dyndep, which isn't supported yet");
}

TEST(CMAKE002, S09_AnEdgeNamingAnOutsidePathFailsTheImport) {
    const char* rules = "rule c\n  command = $COMMAND\n";
    EXPECT_EQ(importError(std::string(rules) + "build data.h: c\n  COMMAND = cd /jolt/build && cp /opt/tools/data.txt data.h\nbuild all: phony data.h\n"),
              "the edge \"data.h\" names \"/opt/tools/data.txt\", which is neither below the source or build directory or a dependency's staged "
              "artifact, nor the toolchain, a host program the task may use or /bin/sh");
    // After a flag, and as an input.
    EXPECT_NE(importError(std::string(rules) + "build x.o: c\n  COMMAND = /usr/bin/gcc -I/usr/local/include -c a.c\nbuild all: phony x.o\n")
                  .find("\"/usr/local/include\""),
              std::string::npos);
    EXPECT_NE(importError(std::string(rules) + "build x: c /etc/passwd\n  COMMAND = true\nbuild all: phony x\n").find("\"/etc/passwd\""), std::string::npos);
    // A URL names no path, as xz's -DPACKAGE_URL="https://tukaani.org/xz/",
    // but a file URL names the path after "file://".
    const std::string url = std::string(rules) + "build x.o: c\n  COMMAND = /usr/bin/gcc \"-DPACKAGE_URL=\\\"https://tukaani.org/xz/\\\"\" -c a.c\n"
                                                 "build all: phony x.o\n";
    EXPECT_EQ(imported(url).size(), 1u) << importError(url);
    EXPECT_NE(importError(std::string(rules) + "build x.o: c\n  COMMAND = /usr/bin/gcc -DDATA=\\\"file:///opt/data\\\" -c a.c\nbuild all: phony x.o\n")
                  .find("\"/opt/data\""),
              std::string::npos);
    // The toolchain, the host programs, /bin/sh and the two directories are allowed.
    auto v = imported(std::string(rules) + "build x: c /jolt/src/a\n  COMMAND = /bin/sh -c '/usr/bin/gcc -o /jolt/build/x /jolt/src/a'\nbuild all: phony x\n");
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(command(v[0]), "/bin/sh -c '${toolchain.cc} -o /jolt/build/x /jolt/src/a'");
    // A program's path inside a longer path isn't the program.
    EXPECT_NE(importError(std::string(rules) + "build x: c\n  COMMAND = /usr/bin/gcc-ar x\nbuild all: phony x\n").find("\"/usr/bin/gcc-ar\""), std::string::npos);
}

// What the import says of a compile edge x.o with these arguments: "", or
// the error.
std::string importArguments(const std::string& arguments) {
    auto r = import("rule cc\n  command = /usr/bin/gcc " + arguments + " -c a.c -o x.o\nbuild x.o: cc\nbuild all: phony x.o\n");
    return std::holds_alternative<std::string>(r) ? std::get<std::string>(r) : std::string();
}

// Rule 7 is about absolute paths: a relative one joined to its flag, as
// Meson's -Isrc/libfoo.a.p, is none, whatever letters its first directory has.
TEST(CMAKE002, S09_ARelativePathJoinedToItsFlagIsntAbsolute) {
    for (const char* arguments : {"-Isrc/libfoo.a.p", "-Isrc/libfoo.a.p -Isrc -I../src/src", "-Llib/x", "-Iinclude/x", "-isysteminc/x", "-FIfoo/x.h", "\"-Ilib/x\""}) {
        EXPECT_EQ(importArguments(arguments), "") << arguments;
    }
}

TEST(CMAKE002, S09_AnAbsolutePathJoinedToItsFlagFailsTheImport) {
    for (const char* flag : {"-I", "-L", "-B", "-F", "-isystem", "-iquote", "-idirafter", "-include", "-imacros", "-isysroot", "-MF", "--sysroot=", "-Wl,-rpath,", "\"-I"}) {
        EXPECT_NE(importArguments(std::string(flag) + "/opt/x").find("the edge \"x.o\" names \"/opt/x\""), std::string::npos) << flag;
    }
}

// The files the edge app reads, where liba.a is archived with these words
// after "rm -f liba.a && ", and libb.a, made the same way, holds liba.a.
std::vector<std::string> readByApp(const std::string& archive) {
    auto v = imported("rule cc\n  command = /usr/bin/gcc -c $in -o $out\n"
                      "rule ar\n  command = rm -f $out && " + archive + " $out $in\n"
                      "rule link\n  command = /usr/bin/gcc -o $out $in\n"
                      "build a.o: cc /jolt/src/a.c\nbuild b.o: cc /jolt/src/b.c\nbuild m.o: cc /jolt/src/m.c\n"
                      "build liba.a: ar a.o\nbuild libb.a: ar b.o liba.a\n"
                      "build app: link m.o libb.a\nbuild all: phony app\n");
    std::vector<std::string> paths;
    for (const auto& e : v) {
        if (e.label != "app") continue;
        for (const auto& in : e.inputs) paths.push_back(in.path);
    }
    return paths;
}

// A thin archive names its members and doesn't hold them: what reads one
// reads them too, and those of a thin archive among them.
TEST(CMAKE002, AnEdgeThatReadsAThinArchiveReadsItsMembers) {
    const std::vector<std::string> members{"m.o", "libb.a", "b.o", "liba.a", "a.o"};
    for (const char* archive : {"/usr/bin/ar csrDT", "/usr/bin/ar -csrDT", "/usr/bin/ar qcT", "/usr/bin/ar --thin csrD", "/usr/bin/ar csrD --thin"}) {
        EXPECT_EQ(readByApp(archive), members) << archive;
    }
    for (const char* archive : {"/usr/bin/ar csrD", "/usr/bin/ar qc", "/usr/bin/ar crs"}) {
        EXPECT_EQ(readByApp(archive), (std::vector<std::string>{"m.o", "libb.a"})) << archive;
    }
}

TEST(CMAKE002, AnOutputOutsideTheBuildDirectoryFailsTheImport) {
    EXPECT_EQ(importError("rule c\n  command = true\nbuild /jolt/src/gen.h: c\nbuild all: phony /jolt/src/gen.h\n"),
              "the edge \"/jolt/src/gen.h\" has the output \"/jolt/src/gen.h\", which is outside the build directory");
}

TEST(CMAKE002, GeneratorEdgesArentImportedAndTheirOutputsAreConfiguredFiles) {
    auto v = imported("rule c\n  command = true\nrule g\n  command = true\n  generator = 1\n"
                      "build build.ninja: g /jolt/src/CMakeLists.txt\n"
                      "build x: c build.ninja\n"
                      "build all: phony x\n");
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].inputs, (std::vector<ninja::FileRef>{{ninja::FileRef::Kind::configured, "build.ninja", 0}}));
    // The build directory itself, as CMake orders on it, is no file to read.
    auto dot = imported("rule c\n  command = true\nbuild order: phony || .\nbuild x: c || order\nbuild all: phony x\n");
    ASSERT_EQ(dot.size(), 1u);
    EXPECT_TRUE(dot[0].inputs.empty());
    // A build file nothing builds and configure didn't write.
    EXPECT_EQ(importError("rule c\n  command = true\nbuild x: c missing.h\nbuild all: phony x\n"),
              "the edge \"x\" reads \"missing.h\", which no edge builds and the configure job didn't write");
}

TEST(CMAKE002, ACycleOfEdgesFailsTheImport) {
    // ENGINE-INV-001
    EXPECT_EQ(importError("rule c\n  command = true\nbuild a: c b\nbuild b: c a\nbuild all: phony a\n"), "a dependency cycle: \"a\" -> \"b\" -> \"a\"");
}

TEST(CMAKE002, S16_AnEdgeThatOnlyMakesLinksRunsInTheJobThatBuildsTheirTarget) {
    // As CMake writes a shared library with VERSION and SOVERSION and an
    // executable with VERSION that links it.
    const char* graph = R"(rule C_COMPILER
  command = /usr/bin/gcc -o $out -c $in
  description = Building C object $out
rule C_SHARED_LIBRARY_LINKER
  command = $PRE_LINK && /usr/bin/gcc -shared -Wl,-soname,$SONAME -o $TARGET_FILE $in && $POST_BUILD
  description = Linking C shared library $TARGET_FILE
rule C_EXECUTABLE_LINKER
  command = $PRE_LINK && /usr/bin/gcc $in -o $TARGET_FILE $LINK_LIBRARIES && $POST_BUILD
  description = Linking C executable $TARGET_FILE
rule CMAKE_SYMLINK_LIBRARY
  command = /opt/cmake/bin/cmake -E cmake_symlink_library $in $SONAME $out && $POST_BUILD
  description = Creating library symlink $out
rule CMAKE_SYMLINK_EXECUTABLE
  command = /opt/cmake/bin/cmake -E cmake_symlink_executable $in $out && $POST_BUILD
  description = Creating executable symlink $out
build CMakeFiles/foo.dir/foo.c.o: C_COMPILER /jolt/src/foo.c
build libfoo.so.1.2.3: C_SHARED_LIBRARY_LINKER CMakeFiles/foo.dir/foo.c.o
  PRE_LINK = :
  POST_BUILD = :
  SONAME = libfoo.so.1
  TARGET_FILE = libfoo.so.1.2.3
build libfoo.so.1 libfoo.so: CMAKE_SYMLINK_LIBRARY libfoo.so.1.2.3
  POST_BUILD = :
  SONAME = libfoo.so.1
build CMakeFiles/tool.dir/main.c.o: C_COMPILER /jolt/src/main.c
build tool-2.0: C_EXECUTABLE_LINKER CMakeFiles/tool.dir/main.c.o | libfoo.so.1.2.3 || libfoo.so libfoo.so
  PRE_LINK = :
  POST_BUILD = :
  LINK_LIBRARIES = libfoo.so.1.2.3
  TARGET_FILE = tool-2.0
build tool: CMAKE_SYMLINK_EXECUTABLE tool-2.0
  POST_BUILD = :
build foo: phony libfoo.so
build all: phony libfoo.so tool
)";
    auto v = imported(graph);
    std::vector<std::string> labels;
    for (const auto& e : v) labels.push_back(e.label);
    // No job of its own for the links.
    EXPECT_EQ(labels, (std::vector<std::string>{"CMakeFiles/foo.dir/foo.c.o", "libfoo.so.1.2.3", "CMakeFiles/tool.dir/main.c.o", "tool-2.0"}));
    const auto* lib = find(v, "libfoo.so.1.2.3");
    ASSERT_TRUE(lib);
    EXPECT_EQ(lib->description, "Linking C shared library libfoo.so.1.2.3");
    EXPECT_EQ(lib->outputs, (std::vector<std::string>{"libfoo.so.1.2.3", "libfoo.so.1", "libfoo.so"}));
    EXPECT_EQ(lib->inputs, (std::vector<ninja::FileRef>{{ninja::FileRef::Kind::edge, "CMakeFiles/foo.dir/foo.c.o", 0}}));
    EXPECT_EQ(command(*lib), ": && ${toolchain.cc} -shared -Wl,-soname,libfoo.so.1 -o libfoo.so.1.2.3 CMakeFiles/foo.dir/foo.c.o && : && "
                             "${host.cmake} -E cmake_symlink_library libfoo.so.1.2.3 libfoo.so.1 libfoo.so.1 libfoo.so && :");
    const auto* tool = find(v, "tool-2.0");
    ASSERT_TRUE(tool);
    EXPECT_EQ(tool->outputs, (std::vector<std::string>{"tool-2.0", "tool"}));
    // A job that reads a link reads it from the job that builds its target.
    EXPECT_EQ(tool->inputs, (std::vector<ninja::FileRef>{{ninja::FileRef::Kind::edge, "CMakeFiles/tool.dir/main.c.o", 2},
                                                         {ninja::FileRef::Kind::edge, "libfoo.so.1.2.3", 1},
                                                         {ninja::FileRef::Kind::edge, "libfoo.so", 1}}));
    EXPECT_EQ(command(*tool), ": && ${toolchain.cc} CMakeFiles/tool.dir/main.c.o -o tool-2.0 libfoo.so.1.2.3 && : && "
                              "${host.cmake} -E cmake_symlink_executable tool-2.0 tool && :");
    // A target named by its link is the job that builds the link's target.
    auto o = options();
    o.targets = {"tool"};
    auto only = imported(graph, o);
    ASSERT_FALSE(only.empty());
    EXPECT_EQ(only.back().label, "tool-2.0");
    // Only the edges that make links are merged.
    auto g = parse({{"build.ninja", graph}});
    EXPECT_FALSE(ninja::MakesLinksOnly(*edge(g, "libfoo.so.1.2.3")));
    EXPECT_TRUE(ninja::MakesLinksOnly(*edge(g, "libfoo.so.1")));
    EXPECT_TRUE(ninja::MakesLinksOnly(*edge(g, "tool")));
}

TEST(CMAKE002, Rule9_ACustomCommandThatOnlyMakesLinksRunsInTheJobThatBuildsTheirTarget) {
    auto graph = [](const std::string& command) {
        return "rule LINK\n  command = /usr/bin/gcc $in -o $out\nrule CUSTOM_COMMAND\n  command = $COMMAND\n"
               "build bin/tool: LINK /jolt/src/tool.c\n"
               "build bin/alias | ${cmake_ninja_workdir}bin/alias: CUSTOM_COMMAND bin/tool || everything\n  COMMAND = " +
               command + "\nbuild everything: phony bin/tool\nbuild all: phony bin/alias\n";
    };
    const std::string cmake = "cd /jolt/build/tools && /opt/cmake/bin/cmake -E create_symlink ";
    auto v = imported(graph(cmake + "tool /jolt/build/./bin/alias"));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].outputs, (std::vector<std::string>{"bin/tool", "bin/alias"}));
    EXPECT_EQ(command(v[0]), "${toolchain.cc} /jolt/src/tool.c -o bin/tool && ( cd /jolt/build/tools && "
                             "${host.cmake} -E create_symlink tool /jolt/build/./bin/alias )");
    // One that does something else too, or whose link names something else,
    // is a job of its own.
    EXPECT_EQ(imported(graph(cmake + "tool /jolt/build/bin/alias && /opt/cmake/bin/cmake -E touch x")).size(), 2u);
    EXPECT_EQ(imported(graph(cmake + "other /jolt/build/bin/alias")).size(), 2u);
}

// ---- the import job's result and the jobs it creates

TEST(CMAKE002, TheImportedEdgesBecomeCmakeEdgeJobs) {
    dsl::DeclaredJob imp;
    imp.id = "mini@linux-amd64-gcc/cmake#1";
    imp.kind = "cmake.import";
    imp.rule = "cmake";
    imp.hosts = {"cmake", "ninja", "python3"};
    imp.fields["srcdir"] = Value::Path("third_party/mini/src");
    imp.fields["configured"] = Value::List({Value::Generated("mini@linux-amd64-gcc/cmake#0", "build/")});
    auto created = native::CreatedJobs(imp, native::EncodeEdges("cmake.import", importMini()));
    ASSERT_TRUE(std::holds_alternative<std::vector<native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<native::CreatedJob>>(created);
    ASSERT_EQ(jobs.size(), 4u);
    const auto& a = jobs[1];
    EXPECT_EQ(a.label, "CMakeFiles/mini.dir/a.c.o");
    EXPECT_EQ(a.job.id, "mini@linux-amd64-gcc/cmake#1.1");
    EXPECT_EQ(a.job.kind, "cmake.edge");
    EXPECT_EQ(a.job.outputs, (std::vector<std::string>{"build/CMakeFiles/mini.dir/a.c.o"}));
    EXPECT_EQ(a.job.inputs, (std::vector<Value>{Value::Path("third_party/mini/src/a.c"), Value::Generated("mini@linux-amd64-gcc/cmake#1.0", "build/gen.h")}));
    ASSERT_EQ(a.job.run.size(), 3u);
    EXPECT_EQ(text(a.job.run[0]), "/bin/sh");
    EXPECT_EQ(text(a.job.run[1]), "-c");
    EXPECT_TRUE(text(a.job.run[2]).starts_with("<toolchain.cc>  -I/jolt/build")) << text(a.job.run[2]);
    EXPECT_EQ(a.job.hosts, imp.hosts);
    EXPECT_EQ(a.job.system_programs, (std::vector<std::string>{"/bin/sh"}));
    EXPECT_EQ(a.job.fields.at("depfile").Plain(), "CMakeFiles/mini.dir/a.c.o.d");
    EXPECT_EQ(a.job.fields.at("description").Plain(), "Building C object CMakeFiles/mini.dir/a.c.o");
    // A srcdir in a dependency's artifact: its files are that job's outputs.
    imp.fields["srcdir"] = Value::Generated("mini_src@linux-amd64-gcc/http.get#0", "tree/");
    auto fromDep = native::CreatedJobs(imp, native::EncodeEdges("cmake.import", importMini()));
    ASSERT_TRUE(std::holds_alternative<std::vector<native::CreatedJob>>(fromDep));
    EXPECT_EQ(std::get<std::vector<native::CreatedJob>>(fromDep)[1].job.inputs.front(), Value::Generated("mini_src@linux-amd64-gcc/http.get#0", "tree/a.c"));
    EXPECT_TRUE(std::holds_alternative<std::string>(native::CreatedJobs(imp, "damaged")));
}

TEST(CMAKE002, S15_APathIntoADependencyWithParametersIsAFileOfThatArtifact) {
    // A dependency built with parameters other than their defaults is staged
    // in a directory "<task>+<param>=<value>" (ENGINE-004): the "=" is part of
    // the path, while "=/" still separates two paths.
    const char* graph = "rule cc\n  command = /usr/bin/gcc $FLAGS -c $in -o $out\n"
                        "build a.o: cc /jolt/src/a.c\n"
                        "  FLAGS = -I/jolt/deps/linux-amd64-gcc/zlib+pic=true+shared=false/cmake/install/include -ffile-prefix-map=/jolt/src=/jolt/src\n"
                        "build all: phony a.o\n";
    auto o = options();
    o.dependencies = {"/jolt/deps/linux-amd64-gcc/zlib+pic=true+shared=false/cmake/install"};
    auto v = imported(graph, o);
    ASSERT_EQ(v.size(), 1u);
    using K = ninja::FileRef::Kind;
    EXPECT_EQ(v[0].inputs, (std::vector<ninja::FileRef>{{K::source, "a.c", 0}, {K::dependency, "include", 0}}));
    // Without that dependency the whole path is named as outside.
    EXPECT_NE(importError(graph).find("\"/jolt/deps/linux-amd64-gcc/zlib+pic=true+shared=false/cmake/install/include\""), std::string::npos) << importError(graph);
}

TEST(CMAKE002, S15_APathIntoADependencysStagedArtifactIsAFileOfThatArtifact) {
    const char* graph = "rule cc\n  command = /usr/bin/gcc $FLAGS -c $in -o $out\n"
                        "rule link\n  command = /usr/bin/gcc $in -o $out $LIBS\n"
                        "build a.o: cc /jolt/src/a.c\n  FLAGS = -isystem /jolt/deps/linux-amd64-gcc/zlib/cmake/install/include\n"
                        "build app: link a.o /jolt/deps/linux-amd64-gcc/zlib/cmake/install/lib/libz.a\n"
                        "  LIBS = -Wl,-rpath,/jolt/deps/linux-amd64-gcc/zlib/cmake/install/lib /jolt/deps/linux-amd64-gcc/zlib/cmake/install/lib/libz.a\n"
                        "build all: phony app\n";
    auto o = options();
    o.dependencies = {"/jolt/deps/linux-amd64-gcc/zlib/cmake/install"};
    auto v = imported(graph, o);
    ASSERT_EQ(v.size(), 2u);
    using K = ninja::FileRef::Kind;
    EXPECT_EQ(v[0].inputs, (std::vector<ninja::FileRef>{{K::source, "a.c", 0}, {K::dependency, "include", 0}}));
    EXPECT_EQ(v[1].inputs, (std::vector<ninja::FileRef>{{K::edge, "a.o", 0}, {K::dependency, "lib/libz.a", 0}, {K::dependency, "lib", 0}}));
    // The command keeps the fixed paths, the same on every machine.
    EXPECT_NE(command(v[0]).find("-isystem /jolt/deps/linux-amd64-gcc/zlib/cmake/install/include"), std::string::npos) << command(v[0]);
    // Without that dependency, the path is outside.
    EXPECT_NE(importError(graph).find("\"/jolt/deps/linux-amd64-gcc/zlib/cmake/install/include\""), std::string::npos);

    // The jobs read them from the dependency's artifact.
    dsl::DeclaredJob imp;
    imp.id = "mini@linux-amd64-gcc/cmake#1";
    imp.kind = "cmake.import";
    imp.fields["srcdir"] = Value::Path("mini/src");
    imp.fields["configured"] = Value::List({Value::Generated("mini@linux-amd64-gcc/cmake#0", "build/")});
    const Value prefix = Value::Generated("zlib@linux-amd64-gcc/cmake#2", "install/");
    imp.fields["prefix_path"] = Value::List({prefix});
    auto created = native::CreatedJobs(imp, native::EncodeEdges("cmake.import", v));
    ASSERT_TRUE(std::holds_alternative<std::vector<native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<native::CreatedJob>>(created);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(jobs[0].job.inputs, (std::vector<Value>{Value::Path("mini/src/a.c"), Value::Generated(prefix.producer, "install/include")}));
    EXPECT_EQ(jobs[1].job.inputs[1], Value::Generated(prefix.producer, "install/lib/libz.a"));
    EXPECT_EQ(jobs[0].job.fields.at("dependencies"), Value::List({prefix}));
    // An index past the import job's prefix_path is a damaged result.
    imp.fields.erase("prefix_path");
    EXPECT_TRUE(std::holds_alternative<std::string>(native::CreatedJobs(imp, native::EncodeEdges("cmake.import", v))));
}

// ---- the primitives

namespace {

cxx::Context context(std::string toolchain = "gcc") {
    cxx::Context c;
    c.config_name = toolchain == "msvc" ? "windows-amd64-msvc" : "linux-amd64-gcc";
    c.toolchain = std::move(toolchain);
    c.target_os = "linux";
    c.task_name = "mini";
    c.files_below = [](const std::string&) { return std::vector<std::string>{"mini/src/CMakeLists.txt", "mini/src/a.c"}; };
    return c;
}

}  // namespace

TEST(CMAKE002, TheConfigureJobWritesTheNinjaGraphAtFixedPaths) {
    cxx::FieldValues f;
    f.emplace("srcdir", Value::Path("mini/src"));
    f.emplace("options", Value::List({Value::String("MINI_UNUSED=1")}));
    auto r = native::Translate("cmake.configure", f, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    std::string a;
    for (const auto& v : c.run) a += (a.empty() ? "" : " ") + text(v);
    EXPECT_TRUE(a.starts_with("<host.cmake> -S /jolt/src -B /jolt/build -G Ninja -DCMAKE_BUILD_TYPE=Release")) << a;
    EXPECT_NE(a.find("-DCMAKE_MAKE_PROGRAM=<host.ninja>"), std::string::npos) << a;
    EXPECT_TRUE(a.ends_with("-DMINI_UNUSED=1")) << a;
    EXPECT_EQ(a.find("file-prefix-map"), std::string::npos) << a;
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"build/"}));
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Path("mini/src/CMakeLists.txt"), Value::Path("mini/src/a.c")}));
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"cmake", "ninja"}));
    // generator Ninja is accepted: it is always Ninja.
    f.emplace("generator", Value::String("Ninja"));
    EXPECT_FALSE(native::Check("cmake.configure", f, "mini").has_value());
    EXPECT_TRUE(std::holds_alternative<cxx::Command>(native::Translate("cmake.configure", f, context())));
}

// CMAKE-001's rule on cmake.generator in the native mode.
TEST(CMAKE001, S20_AnotherGeneratorThanNinjaNeedsOpaqueTrue) {
    cxx::FieldValues f;
    f.emplace("srcdir", Value::Path("mini/src"));
    f.emplace("generator", Value::String("Unix Makefiles"));
    auto e = native::Check("cmake.configure", f, "mini", [](const std::string& field) { return "cmake." + field; });
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->field, "generator");
    EXPECT_EQ(e->message, "the task \"mini\" sets cmake.generator to \"Unix Makefiles\", which needs cmake.opaque = true: with cmake.opaque = false, "
                          "rule.cmake always generates Ninja files");
    EXPECT_FALSE(native::Check("cmake.import", f, "mini").has_value());
    EXPECT_TRUE(std::holds_alternative<std::string>(native::Translate("cmake.configure", f, context())));
}

TEST(CMAKE002, S13_MsvcIsntSupported) {
    cxx::FieldValues f;
    f.emplace("srcdir", Value::Path("mini/src"));
    auto r = native::Translate("cmake.configure", f, context("msvc"));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the task \"mini\" can't use rule.cmake in the configuration \"windows-amd64-msvc\": its toolchain is msvc, "
                                        "which rule.cmake doesn't support");
}

TEST(CMAKE002, TheImportAndInstallJobs) {
    cxx::FieldValues imp;
    imp.emplace("configured", Value::List({Value::Generated("c", "build/")}));
    imp.emplace("srcdir", Value::Path("mini/src"));
    auto r = native::Translate("cmake.import", imp, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r));
    EXPECT_TRUE(std::get<cxx::Command>(r).run.empty());
    EXPECT_EQ(std::get<cxx::Command>(r).outputs, (std::vector<std::string>{"cmake.edges"}));
    // The programs the imported jobs run; those the task grants are added by
    // the evaluator (DSL-015).
    EXPECT_EQ(std::get<cxx::Command>(r).hosts, (std::vector<std::string>{"cmake", "ninja"}));

    cxx::FieldValues ins;
    ins.emplace("configured", Value::List({Value::Generated("c", "build/")}));
    ins.emplace("imported", Value::List({Value::Generated("i", "cmake.edges")}));
    ins.emplace("srcdir", Value::Path("mini/src"));
    ins.emplace("libs", Value::List({Value::String("mini")}));
    auto in = native::Translate("cmake.install", ins, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(in));
    const auto& c = std::get<cxx::Command>(in);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "install/lib/libmini.a"}));
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Generated("c", "build/"), Value::Generated("i", "cmake.edges")}));
    ASSERT_FALSE(c.steps.empty());
    std::string a;
    for (std::size_t k = 0; k < c.steps[0].second; ++k) a += (a.empty() ? "" : " ") + text(c.run[k]);
    EXPECT_EQ(a, "<host.cmake> -E env DESTDIR=<out> <host.cmake> --install /jolt/build");
}

// A graph that CMake wrote on Windows: its paths on the job's drive with
// either slash, its commands those of a program and not of a shell.
TEST(CMakeNative, CMAKE002_AGraphMadeOnWindows) {
    const std::string text = R"(rule cc
  command = C:\mingw64\bin\gcc.exe $FLAGS -MD -MF $DEP_FILE -o $out -c $in
  depfile = $DEP_FILE
  deps = gcc
rule link
  command = cmd.exe /C "cd . && C:\mingw64\bin\gcc.exe $in -o $out && cd ."
build obj/a.c.obj: cc J$:/jolt/src/a.c
  DEP_FILE = obj\a.c.obj.d
  FLAGS = -IJ:/jolt/src/include -isystem J:/jolt/deps/w/zlib/include
build obj/b$ c.obj: cc J$:/jolt/src/b$ c.c
  DEP_FILE = obj\b.d
build app.exe: link obj/a.c.obj obj/b$ c.obj
build J$:/jolt/build/copy: phony app.exe
build all: phony J$:\jolt\build\copy
default all
)";
    auto g = ninja::Parse("build.ninja", [&](const std::string&) -> std::optional<std::string> { return text; }, true);
    ASSERT_TRUE(std::holds_alternative<ninja::Graph>(g)) << std::get<std::string>(g);
    ninja::ImportOptions o;
    o.windows = true;
    o.source_dir = "J:/jolt/src";
    o.build_dir = "J:/jolt/build";
    o.programs = {{"C:/mingw64/bin/gcc.exe", "toolchain.cc"}, {"C:\\mingw64\\bin\\gcc.exe", "toolchain.cc"}};
    o.dependencies = {"J:/jolt/deps/w/zlib"};
    auto r = ninja::Import(std::get<ninja::Graph>(g), o);
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& e = std::get<std::vector<ninja::Imported>>(r);
    ASSERT_EQ(e.size(), 3u);
    using K = ninja::FileRef::Kind;
    EXPECT_EQ(e[0].inputs, (std::vector<ninja::FileRef>{{K::source, "a.c", 0}, {K::dependency, "include", 0}}));
    EXPECT_EQ(e[0].depfile, "obj/a.c.obj.d");
    ASSERT_EQ(e[0].command.size(), 2u);
    EXPECT_EQ(e[0].command[0].text, "toolchain.cc");
    EXPECT_EQ(e[0].command[1].text, " -IJ:/jolt/src/include -isystem J:/jolt/deps/w/zlib/include -MD -MF obj\\a.c.obj.d -o obj/a.c.obj -c J:/jolt/src/a.c");
    EXPECT_NE(e[1].command[1].text.find("-o \"obj/b c.obj\" -c \"J:/jolt/src/b c.c\""), std::string::npos) << e[1].command[1].text;
    EXPECT_EQ(e[2].label, "app.exe");
    ASSERT_EQ(e[2].command.size(), 3u);
    EXPECT_EQ(e[2].command[0].text, "cmd.exe /C \"cd . && ");
    EXPECT_EQ(e[2].command[2].text, " obj/a.c.obj \"obj/b c.obj\" -o app.exe && cd .\"");

    // A program in quotes, as one below a directory with a space is.
    const std::string quoted = R"(rule custom
  command = cmd.exe /C "cd /D J:\jolt\build && "C:\Program Files\CMake\bin\cmake.exe" -E echo "x" > x.c"
build x.c: custom || J$:/jolt/build/CMakeFiles
  pool = console
build y.c: custom
  command = "C:\Program Files\Other\x.exe" y
)";
    auto q = ninja::Parse("build.ninja", [&](const std::string&) -> std::optional<std::string> { return quoted; }, true);
    ASSERT_TRUE(std::holds_alternative<ninja::Graph>(q)) << std::get<std::string>(q);
    auto p = o;
    p.configured = [](const std::string&) { return true; };
    p.programs = {{"C:/Program Files/CMake/bin/cmake.exe", "host.cmake"}, {"C:\\Program Files\\CMake\\bin\\cmake.exe", "host.cmake"}};
    p.targets = {"x.c"};
    r = ninja::Import(std::get<ninja::Graph>(q), p);
    ASSERT_TRUE(std::holds_alternative<std::vector<ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto x = std::get<std::vector<ninja::Imported>>(r).at(0).command;
    ASSERT_EQ(x.size(), 3u);
    EXPECT_EQ(x[1].text, "host.cmake");
    EXPECT_EQ(x[2].text, "\" -E echo \"x\" > x.c\"");
    p.targets = {"y.c"};
    r = ninja::Import(std::get<ninja::Graph>(q), p);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("names \"C:\\Program Files\\Other\\x.exe\""), std::string::npos) << std::get<std::string>(r);

    o.programs.clear();
    r = ninja::Import(std::get<ninja::Graph>(g), o);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("names \"C:\\mingw64\\bin\\gcc.exe\""), std::string::npos) << std::get<std::string>(r);
}

TEST(CMAKE001, Rule26_OnlyCMakesOwnChecksOfAMacAreNotReported) {
    const std::vector<std::string> places = {"/Users/u/ws/third_party/zlib", "/Users/u/cache/jobs/1"};
    for (const char* p : {"/usr/bin/sw_vers", "/usr/bin/xcrun", "/usr/bin/xcode-select", "/opt/homebrew/bin/brew", "/usr/local/bin/brew"}) {
        EXPECT_TRUE(native::IsMacCheck("execute", p, places)) << p;
        EXPECT_FALSE(native::IsMacCheck("read", p, places)) << p;
    }
    for (const char* p : {"/usr/bin/uuidgen", "/usr/bin/git", "/Users/u/ws/xcrun"}) EXPECT_FALSE(native::IsMacCheck("execute", p, places)) << p;
    for (const char* p : {"/Users/u", "/Users/u/ws", "/Users/u/ws/third_party", "/Users/u/cache/jobs"}) {
        EXPECT_TRUE(native::IsMacCheck("list", p, places)) << p;
        EXPECT_FALSE(native::IsMacCheck("read", p, places)) << p;
        EXPECT_FALSE(native::IsMacCheck("write", p, places)) << p;
    }
    for (const char* p : {"/Users/u/ws/third_party/zlib", "/Users/u/ws/other", "/Users/u/w", "/Users/u/cache/jobs/2"}) {
        EXPECT_FALSE(native::IsMacCheck("list", p, places)) << p;
    }
}
