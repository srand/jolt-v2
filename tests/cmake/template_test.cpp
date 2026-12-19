// Unit tests of the expansion of rule.cmake.template (CMAKE-004): CMake's
// configure_file(... @ONLY) semantics, file names and checks.
#include "cmake/template.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>

using jolt::cmake::tmpl::DirError;
using jolt::cmake::tmpl::Expand;
using jolt::cmake::tmpl::IsName;
using jolt::cmake::tmpl::IsOff;
using jolt::cmake::tmpl::OutputName;

namespace {

std::string expand(const std::string& in, const std::map<std::string, std::string>& values) {
    auto r = Expand(in, values);
    EXPECT_TRUE(r.missing.empty()) << in;
    return r.text;
}

}  // namespace

// Rule 3.
TEST(CMAKE004, Unit_OutputNameDropsTheLastSuffix) {
    EXPECT_EQ(OutputName("config.h.in"), "config.h");
    EXPECT_EQ(OutputName("config.h.cmake"), "config.h");
    EXPECT_EQ(OutputName("FooConfig.cmake.in"), "FooConfig.cmake");
    EXPECT_EQ(OutputName("sub/run.sh.in"), "run.sh");
    EXPECT_EQ(OutputName("version.in.cmake"), "version.in");
    EXPECT_FALSE(OutputName("config.h"));
    EXPECT_FALSE(OutputName(".in"));
    EXPECT_FALSE(OutputName(".cmake"));
    EXPECT_FALSE(OutputName("sub/.in"));
    EXPECT_FALSE(OutputName("config.h.IN"));
}

// Rule 2.
TEST(CMAKE004, Unit_TemplateDirIsARelativePathWithoutDotParts) {
    EXPECT_FALSE(DirError(""));
    EXPECT_FALSE(DirError("calc"));
    EXPECT_FALSE(DirError("include/calc"));
    EXPECT_TRUE(DirError("/abs"));
    EXPECT_TRUE(DirError("a//b"));
    EXPECT_TRUE(DirError("a/"));
    EXPECT_TRUE(DirError("./a"));
    EXPECT_TRUE(DirError("a/../b"));
    EXPECT_TRUE(DirError(".."));
    EXPECT_TRUE(DirError("a\\b"));
    EXPECT_TRUE(DirError("C:/x"));
}

// Rules 2 and 4.
TEST(CMAKE004, Unit_NamesOfValues) {
    EXPECT_TRUE(IsName("CALC_VERSION"));
    EXPECT_TRUE(IsName("a/b.c+d-e_9"));
    EXPECT_FALSE(IsName(""));
    EXPECT_FALSE(IsName("A B"));
    EXPECT_FALSE(IsName("A@B"));
    EXPECT_FALSE(IsName("A$"));
}

// Rule 8.
TEST(CMAKE004, Unit_OffValuesAreCMakes) {
    for (const char* off : {"", "0", "n", "N", "no", "No", "NO", "off", "Off", "OFF", "false", "False", "FALSE", "ignore", "IGNORE", "NOTFOUND", "X-NOTFOUND",
                            "UNISTD-NOTFOUND", "-NOTFOUND"}) {
        EXPECT_TRUE(IsOff(off)) << off;
    }
    for (const char* on : {"1", "ON", "on", "Yes", "Y", "y", "2", "0.0", "00", "abc", "notfound", "x-notfound", "NOTFOUNDX", " ", "TRUE"}) {
        EXPECT_FALSE(IsOff(on)) << on;
    }
}

// Rule 4.
TEST(CMAKE004, Unit_AtReferences) {
    std::map<std::string, std::string> v{{"A", "1"}, {"B", "@A@"}, {"E", ""}, {"a/b.c+d-e", "x"}};
    EXPECT_EQ(expand("@A@ @B@ [@E@] @a/b.c+d-e@\n", v), "1 @A@ [] x\n");
    EXPECT_EQ(expand("user@example.com @@ @ @A@@\n", v), "user@example.com @@ @ 1@\n");
    EXPECT_EQ(expand("@@A@\n", v), "@1\n");
    EXPECT_EQ(expand("x@A@A@\n", v), "x1A@\n");
    EXPECT_EQ(expand("${A} $ENV{A} $CACHE{A} \\@A\\@ \\n\n", v), "${A} $ENV{A} $CACHE{A} \\@A\\@ \\n\n");
    // A reference doesn't span lines.
    EXPECT_EQ(expand("@A\nA@\n", v), "@A\nA@\n");
}

// Rule 5.
TEST(CMAKE004, Unit_MissingValuesByLineAndName) {
    auto r = Expand("a\n@X@ @A@\n#define Y @Y@ @X@\n", {{"A", "1"}});
    ASSERT_EQ(r.missing.size(), 3u);
    EXPECT_EQ(r.missing[0].line, 2);
    EXPECT_EQ(r.missing[0].name, "X");
    EXPECT_EQ(r.missing[1].line, 3);
    EXPECT_EQ(r.missing[1].name, "Y");
    EXPECT_EQ(r.missing[2].line, 3);
    EXPECT_EQ(r.missing[2].name, "X");
    // An undefined #cmakedefine line's references aren't written, and
    // aren't missing.
    EXPECT_TRUE(Expand("#cmakedefine X \"@Z@\"\n", {}).missing.empty());
}

// Rule 6.
TEST(CMAKE004, Unit_CMakeDefine) {
    std::map<std::string, std::string> v{{"ON1", "1"}, {"OFF1", "OFF"}, {"NAME", "calc"}};
    EXPECT_EQ(expand("#cmakedefine ON1\n", v), "#define ON1\n");
    EXPECT_EQ(expand("#cmakedefine OFF1\n", v), "/* #undef OFF1 */\n");
    EXPECT_EQ(expand("#cmakedefine MISSING 1\n", v), "/* #undef MISSING */\n");
    EXPECT_EQ(expand("#  \tcmakedefine\t ON1 \"@NAME@\" // #  \tcmakedefine x\n", v), "#  \tdefine\t ON1 \"calc\" // #  \tdefine x\n");
    EXPECT_EQ(expand("  # cmakedefine OFF1 trailing\n", v), "/* #undef OFF1 */\n");
    EXPECT_EQ(expand("/* #cmakedefine ON1 */\n", v), "/* #define ON1 */\n");
    // Another indentation's #cmakedefine stays.
    EXPECT_EQ(expand("#cmakedefine ON1 #  cmakedefine\n", v), "#define ON1 #  cmakedefine\n");
    // Not a #cmakedefine line: no space.
    EXPECT_EQ(expand("#cmakedefineON1\n", v), "#cmakedefineON1\n");
    // An empty name, as CMake allows, has no entry in values.
    EXPECT_EQ(expand("#cmakedefine @NAME@\n", v), "/* #undef  */\n");
    EXPECT_EQ(expand("#cmakedefine \n", v), "/* #undef  */\n");
    EXPECT_EQ(expand("#cmakedefine\t\t\n", v), "/* #undef  */\n");
    EXPECT_EQ(expand("# cmakedefine  ;ON1 # cmakedefine ON1\n", v), "/* #undef  */\n");
    EXPECT_TRUE(Expand("#cmakedefine @Z@\n", {{"", "1"}}).missing.empty());
    EXPECT_EQ(expand("#cmakedefine \n", {{"", "1"}}), "/* #undef  */\n");
}

// Rule 7.
TEST(CMAKE004, Unit_CMakeDefine01) {
    std::map<std::string, std::string> v{{"T", "ON"}, {"F", "no"}, {"N", "x"}};
    EXPECT_EQ(expand("#cmakedefine01 T\n", v), "#define T 1\n");
    EXPECT_EQ(expand("#cmakedefine01 F\n", v), "#define F 0\n");
    EXPECT_EQ(expand("#cmakedefine01 MISSING\n", v), "#define MISSING 0\n");
    EXPECT_EQ(expand("# cmakedefine01 T // @N@", v), "# define T // x 1\n");
    // An empty name, as CMake allows, has no entry in values.
    EXPECT_EQ(expand("#cmakedefine01 \n", v), "#define  0\n");
    EXPECT_EQ(expand("#cmakedefine01 -x @N@\n", v), "#define -x x 0\n");
    EXPECT_EQ(expand("#cmakedefine01 #cmakedefine01 T\n", v), "#define #define T 0\n");
}

// Rule 9: lines as CMake reads and writes them.
TEST(CMAKE004, Unit_LineEndings) {
    EXPECT_EQ(expand("", {}), "");
    // CMake writes the last line with a newline too.
    EXPECT_EQ(expand("a", {}), "a\n");
    EXPECT_EQ(expand("a\r\nb\r\n", {}), "a\nb\n");
    EXPECT_EQ(expand("a\r\nb\r", {}), "a\nb\n");
    EXPECT_EQ(expand("a\r\r\n", {}), "a\r\n");
    EXPECT_EQ(expand("a\n\r", {}), "a\n\n");
    EXPECT_EQ(expand("\n\n", {}), "\n\n");
    EXPECT_EQ(expand("a\rb\n", {}), "a\rb\n");
    const std::string bytes("\xff\xfe\0x\n", 5);
    EXPECT_EQ(expand(bytes, {}), bytes);
    // A NUL byte is copied as any other byte, in a line that holds @, $
    // or \ too, where CMake would cut the line short (rule 9).
    const std::string nul("a\0b @N@ ${X} \\\0c\n#cmakedefine T \0@N@\n", 37);
    EXPECT_EQ(expand(nul, {{"N", "x"}, {"T", "1"}}), std::string("a\0b x ${X} \\\0c\n#define T \0x\n", 28));
}
